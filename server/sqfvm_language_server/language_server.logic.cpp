#include "language_server.hpp"

#include "analysis/sqf_ast/sqf_ast_analyzer.hpp"
#include "analysis/config_ast/config_ast_analyzer.hpp"


#include <string_view>
#include <fstream>
#include <utility>
#include <vector>
#include <set>
#include <sstream>
#include <unordered_set>
#include <algorithm>
#include <cctype>
#include <system_error>
#include <thread>
#include <iterator>
#include <unordered_map>

#if defined(__GNUC__)
#include <date/tz.h>
#endif

using namespace std::string_view_literals;
using namespace sqlite_orm;

namespace {
    constexpr auto workspace_progress_token = "sqfvm-workspace-index";

    bool path_component_equal(const std::filesystem::path &left, const std::filesystem::path &right) {
#if defined(_WIN32)
        return iequal(left.string(), right.string());
#else
        return left == right;
#endif
    }

    bool path_is_same_or_descendant_of(
            const std::filesystem::path &path,
            const std::filesystem::path &base) {
        const auto normalized_path = path.lexically_normal();
        const auto normalized_base = base.lexically_normal();
        auto path_it = normalized_path.begin();
        auto base_it = normalized_base.begin();
        for (; base_it != normalized_base.end(); ++base_it, ++path_it) {
            if (path_it == normalized_path.end() || !path_component_equal(*path_it, *base_it))
                return false;
        }
        return true;
    }

    bool path_identity_equal(
            const std::filesystem::path &left,
            const std::filesystem::path &right) {
        return path_is_same_or_descendant_of(left, right)
               && path_is_same_or_descendant_of(right, left);
    }

    std::string lowercase_ascii(std::string value) {
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char value) {
            return static_cast<char>(std::tolower(value));
        });
        return value;
    }

    bool is_likely_include_path(const std::filesystem::path &path) {
        const auto extension = lowercase_ascii(path.extension().string());
        return extension == ".inc" || extension == ".h"
               || extension == ".hh" || extension == ".hpp";
    }

    std::string path_identity_key(const std::filesystem::path &path) {
        auto key = path.lexically_normal().string();
#if defined(_WIN32)
        key = lowercase_ascii(std::move(key));
#endif
        return key;
    }

    std::uint64_t file_timestamp(
            const std::filesystem::file_time_type &last_write_time) {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
#if defined(__GNUC__)
                date::clock_cast<std::chrono::system_clock>(last_write_time).time_since_epoch())
                .count());
#else
                std::chrono::clock_cast<std::chrono::system_clock>(last_write_time).time_since_epoch())
                .count());
#endif
    }

    std::string escape_sql_like(std::string_view value) {
        std::string escaped;
        escaped.reserve(value.size());
        for (const auto character: value) {
            if (character == '\\' || character == '%' || character == '_')
                escaped.push_back('\\');
            escaped.push_back(character);
        }
        return escaped;
    }
}

void sqfvm::language_server::language_server::log_sqlite_migration_report() {
    std::stringstream sstream;
    sstream << "SQLITE migration report:\n";
    for (auto &it: m_context->sync_result()) {
        sstream << it.first << ": ";
        switch (it.second) {
            case sync_schema_result::new_table_created:
                sstream << "new_table_created\n";
                break;
            case sync_schema_result::already_in_sync:
                sstream << "already_in_sync\n";
                break;
            case sync_schema_result::old_columns_removed:
                sstream << "old_columns_removed\n";
                break;
            case sync_schema_result::new_columns_added:
                sstream << "new_columns_added\n";
                break;
            case sync_schema_result::new_columns_added_and_old_columns_removed:
                sstream << "new_columns_added_and_old_columns_removed\n";
                break;
            case sync_schema_result::dropped_and_recreated:
                sstream << "dropped_and_recreated\n";
                break;
        }
    }
    window_logMessage(lsp::data::message_type::Log, sstream.str());
}

bool sqfvm::language_server::language_server::analysis_is_current(
        const std::optional<analysis_scheduler::generation_t> &generation) const {
    return !generation.has_value() || m_analysis_scheduler.is_current(*generation);
}

void sqfvm::language_server::language_server::schedule_analysis() {
    (void) m_analysis_scheduler.schedule();
}

void sqfvm::language_server::language_server::request_workspace_progress() {
    const auto &window = m_client_params.capabilities.window;
    if (!window.has_value() || !window->workDoneProgress.value_or(false))
        return;

    {
        std::lock_guard progress_lock(m_workspace_progress_mutex);
        if (!m_workspace_scan_pending.load(std::memory_order_acquire))
            return;
        m_workspace_progress_started = false;
        m_workspace_progress_finished = false;
    }
    m_rpc.send_request(
            "window/workDoneProgress/create",
            {{"token", workspace_progress_token}},
            [this](const auto &response) {
                if (response.error.has_value())
                    return;
                std::lock_guard progress_lock(m_workspace_progress_mutex);
                if (m_workspace_progress_finished || m_workspace_progress_started)
                    return;
                m_workspace_progress_started = true;
                m_rpc.send({
                        std::nullopt,
                        "$/progress",
                        {
                                {"token", workspace_progress_token},
                                {"value", {
                                        {"kind", "begin"},
                                        {"title", "Indexing SQF workspace"},
                                        {"cancellable", false},
                                        {"message", "Discovering and analysing project files"},
                                }},
                        },
                });
            });
}

void sqfvm::language_server::language_server::finish_workspace_progress(std::string message) {
    std::lock_guard progress_lock(m_workspace_progress_mutex);
    m_workspace_progress_finished = true;
    if (!m_workspace_progress_started)
        return;
    m_rpc.send({
            std::nullopt,
            "$/progress",
            {
                    {"token", workspace_progress_token},
                    {"value", {
                            {"kind", "end"},
                            {"message", std::move(message)},
                    }},
            },
    });
    m_workspace_progress_started = false;
}

void sqfvm::language_server::language_server::queue_document_analysis(
        const ::lsp::data::document_uri &uri,
        const std::filesystem::path &path,
        std::string text,
        std::optional<::lsp::data::integer> version,
        bool is_open) {
    analysis_scheduler::generation_t generation{};
    {
        std::lock_guard lock(m_document_mutex);
        // Content edits must not restart a large initial directory crawl from the
        // first entry. They join its generation and are consumed from the latest
        // overlay snapshot after discovery; normal post-scan edits still invalidate.
        generation = m_workspace_scan_pending.load(std::memory_order_acquire)
                     ? m_analysis_scheduler.current_generation()
                     : m_analysis_scheduler.invalidate();
        auto &overlay = m_document_overlays[uri];
        overlay.path = path.lexically_normal();
        overlay.text = std::move(text);
        overlay.is_open = is_open;
        overlay.generation = generation;
        if (version.has_value()) {
            overlay.version = version;
            m_versions[uri] = *version;
        } else if (!is_open) {
            overlay.version.reset();
            m_versions.erase(uri);
        } else if (auto existing_version = m_versions.find(uri); existing_version != m_versions.end()) {
            overlay.version = existing_version->second;
        }
    }
    m_analysis_scheduler.schedule(generation);
}

std::optional<std::string> sqfvm::language_server::language_server::open_document_text(
        const std::filesystem::path &path) const {
    const auto normalized_path = path.lexically_normal();
    std::lock_guard lock(m_document_mutex);
    for (const auto &[uri, overlay]: m_document_overlays) {
        (void) uri;
        if (overlay.is_open && path_identity_equal(overlay.path, normalized_path))
            return overlay.text;
    }
    return std::nullopt;
}

std::optional<::lsp::data::integer> sqfvm::language_server::language_server::open_document_version(
        const ::lsp::data::document_uri &uri) const {
    std::lock_guard lock(m_document_mutex);
    auto version = m_versions.find(uri);
    if (version != m_versions.end())
        return version->second;

    const auto requested_path = file_uri_to_path(::lsp::data::uri{std::string_view{uri}});
    if (!requested_path.has_value())
        return std::nullopt;
    for (const auto &[overlay_uri, overlay]: m_document_overlays) {
        (void) overlay_uri;
        if (overlay.is_open
            && overlay.version.has_value()
            && path_identity_equal(overlay.path, requested_path->lexically_normal())) {
            return overlay.version;
        }
    }
    return std::nullopt;
}

void sqfvm::language_server::language_server::run_scheduled_analysis(
        analysis_scheduler::generation_t generation) noexcept {
    struct pending_document {
        ::lsp::data::document_uri uri;
        std::filesystem::path path;
        analysis_scheduler::generation_t generation;
    };

    try {
        if (!m_analysis_scheduler.is_current(generation))
            return;
        const bool completes_workspace_index = m_workspace_scan_pending.load(std::memory_order_acquire);
        if (completes_workspace_index && !scan_workspace(generation)) {
            return;
        }
        std::vector<pending_document> pending_documents;
        {
            std::lock_guard lock(m_document_mutex);
            if (!m_analysis_scheduler.is_current(generation))
                return;
            if (completes_workspace_index)
                m_workspace_scan_pending.store(false, std::memory_order_release);
            pending_documents.reserve(m_document_overlays.size());
            for (const auto &[uri, overlay]: m_document_overlays) {
                if (overlay.generation <= generation && overlay.applied_generation < overlay.generation) {
                    pending_documents.push_back({uri, overlay.path, overlay.generation});
                }
            }
        }

        {
            std::lock_guard analysis_lock(m_analyze_mutex);
            if (!m_context || !m_analysis_scheduler.is_current(generation))
                return;
            for (const auto &pending: pending_documents) {
                if (!m_analysis_scheduler.is_current(generation))
                    return;
                const bool is_translation_unit = supports_path(pending.path);
                auto file = get_file_from_path(pending.path, false);
                const bool newly_discovered_include = !file.has_value()
                                                      && !is_translation_unit
                                                      && is_likely_include_path(pending.path);
                if (!file.has_value() && (is_translation_unit || newly_discovered_include))
                    file = get_file_from_path(pending.path, true);
                if (!file.has_value())
                    continue;
                file->is_deleted = false;
                if (is_translation_unit)
                    file->is_outdated = true;
                m_context->storage().update(*file);
                if (newly_discovered_include) {
                    // A previously unresolved include has no dependency edge yet.
                    // Conservatively retry translation units once; successful
                    // preprocessing records precise edges for later changes.
                    mark_all_files_as_outdated();
                } else {
                    mark_related_files_as_outdated(*file);
                }
            }
        }

        analyze_outdated_files(generation);
        if (!m_analysis_scheduler.is_current(generation))
            return;
        finish_workspace_progress("Workspace index ready");

        std::lock_guard document_lock(m_document_mutex);
        for (const auto &pending: pending_documents) {
            auto overlay = m_document_overlays.find(pending.uri);
            if (overlay == m_document_overlays.end() || overlay->second.generation != pending.generation)
                continue;
            overlay->second.applied_generation = pending.generation;
            if (!overlay->second.is_open)
                m_document_overlays.erase(overlay);
        }
    } catch (const std::exception &e) {
        {
            std::lock_guard document_lock(m_document_mutex);
            if (m_analysis_scheduler.is_current(generation))
                m_workspace_scan_pending.store(false, std::memory_order_release);
        }
        finish_workspace_progress("Workspace indexing failed; see the language-server log");
        window_logMessage(
                ::lsp::data::message_type::Error,
                std::string("Scheduled analysis failed: ") + e.what());
    } catch (...) {
        {
            std::lock_guard document_lock(m_document_mutex);
            if (m_analysis_scheduler.is_current(generation))
                m_workspace_scan_pending.store(false, std::memory_order_release);
        }
        finish_workspace_progress("Workspace indexing failed; see the language-server log");
        window_logMessage(::lsp::data::message_type::Error, "Scheduled analysis failed with an unknown error.");
    }
}

bool sqfvm::language_server::language_server::scan_workspace(
        analysis_scheduler::generation_t generation) {
    using database::tables::t_file;
    using database::tables::t_diagnostic;
    using database::tables::t_file_history;
    using database::tables::t_file_include;

    struct discovered_file {
        std::filesystem::path path;
        std::uint64_t timestamp{};
        bool is_translation_unit{};
    };

    if (!m_analysis_scheduler.is_current(generation))
        return false;

    std::unordered_set<std::uint64_t> internal_history_file_ids;
    std::unordered_set<std::string> known_dependency_paths;
    {
        std::lock_guard analysis_lock(m_analyze_mutex);
        if (!m_context || !m_analysis_scheduler.is_current(generation))
            return false;

        auto internal_file_ids = m_context->storage().select(
                &t_file_history::file_fk,
                where(c(&t_file_history::is_external) == false));
        internal_history_file_ids.insert(internal_file_ids.begin(), internal_file_ids.end());

        std::unordered_set<std::uint64_t> dependency_file_ids;
        for (const auto &include: m_context->storage().get_all<t_file_include>()) {
            dependency_file_ids.insert(include.file_included_fk);
            dependency_file_ids.insert(include.file_included_in_fk);
            dependency_file_ids.insert(include.source_file_fk);
        }
        for (const auto &file: m_context->storage().get_all<t_file>()) {
            if (dependency_file_ids.contains(file.id_pk) && !supports_path(file.path))
                known_dependency_paths.insert(path_identity_key(file.path));
        }
    }

    std::vector<discovered_file> discovered_files;
    std::vector<std::filesystem::path> pboprefix_files;
    std::unordered_set<std::string> seen_paths;
    bool enumeration_complete = true;
    for (const auto &workspace_path: m_workspace_paths) {
        std::error_code iterator_error;
        std::filesystem::recursive_directory_iterator iterator(
                workspace_path,
                std::filesystem::directory_options::none,
                iterator_error);
        const std::filesystem::recursive_directory_iterator end;
        if (iterator_error) {
            enumeration_complete = false;
            continue;
        }
        while (iterator != end) {
            if (!m_analysis_scheduler.is_current(generation))
                return false;

            const auto path = iterator->path().lexically_normal();
            std::error_code entry_error;
            const bool is_directory = iterator->is_directory(entry_error);
            if (entry_error) {
                enumeration_complete = false;
            } else if (is_ignored_path(path)) {
                if (is_directory)
                    iterator.disable_recursion_pending();
            } else if (!is_directory) {
                const bool is_regular_file = iterator->is_regular_file(entry_error);
                if (entry_error) {
                    enumeration_complete = false;
                } else if (is_regular_file) {
                    const auto key = path_identity_key(path);
                    const bool is_translation_unit = supports_path(path);
                    const bool is_dependency = known_dependency_paths.contains(key);
                    if (is_translation_unit || is_dependency) {
                        auto last_write_time = iterator->last_write_time(entry_error);
                        if (entry_error) {
                            enumeration_complete = false;
                        } else if (seen_paths.insert(key).second) {
                            discovered_files.push_back({
                                    .path = path,
                                    .timestamp = file_timestamp(last_write_time),
                                    .is_translation_unit = is_translation_unit,
                            });
                        }
                    } else if (iequal(path.filename().string(), "$PBOPREFIX$")
                               || iequal(path.filename().string(), "$PBOPREFIX$.txt")) {
                        pboprefix_files.push_back(path);
                    }
                }
            }

            iterator.increment(iterator_error);
            if (iterator_error) {
                enumeration_complete = false;
                break;
            }
        }
    }

    {
        std::lock_guard analysis_lock(m_analyze_mutex);
        if (!m_context || !m_analysis_scheduler.is_current(generation))
            return false;

        auto &storage = m_context->storage();
        std::unordered_map<std::string, t_file> current_by_path;
        auto current_files = storage.get_all<t_file>();
        current_by_path.reserve(current_files.size());
        for (auto &file: current_files)
            current_by_path.emplace(path_identity_key(file.path), std::move(file));

        bool transaction_started = false;
        try {
            storage.begin_transaction();
            transaction_started = true;
            storage.remove_all<t_file_history>(where(c(&t_file_history::is_external) == false));
            if (enumeration_complete)
                storage.update_all(set(c(&t_file::is_deleted) = true));

            std::vector<t_file> files_invalidating_dependents;
            std::size_t applied_count = 0;
            for (const auto &discovered: discovered_files) {
                const auto current = current_by_path.find(path_identity_key(discovered.path));
                if (current != current_by_path.end()) {
                    auto file = current->second;
                    const bool stale_snapshot = internal_history_file_ids.contains(file.id_pk);
                    const bool changed_on_disk = file.last_changed < discovered.timestamp;
                    const bool invalidate_dependents = file.is_outdated || stale_snapshot || changed_on_disk;
                    file.is_deleted = false;
                    file.is_outdated = discovered.is_translation_unit
                                       ? invalidate_dependents
                                       : false;
                    file.last_changed = discovered.timestamp;
                    storage.update(file);
                    if (invalidate_dependents)
                        files_invalidating_dependents.push_back(file);
                } else if (discovered.is_translation_unit) {
                    t_file file{};
                    file.path = discovered.path.string();
                    file.last_changed = discovered.timestamp;
                    file.is_deleted = false;
                    file.is_outdated = true;
                    storage.insert(file);
                }
                ++applied_count;
                if ((applied_count & 0xffU) == 0
                    && !m_analysis_scheduler.is_current(generation)) {
                    storage.rollback();
                    transaction_started = false;
                    return false;
                }
            }
            for (const auto &changed_file: files_invalidating_dependents)
                mark_related_files_as_outdated(changed_file);
            if (!m_analysis_scheduler.run_if_current(generation, [&] { storage.commit(); })) {
                storage.rollback();
                transaction_started = false;
                return false;
            }
            transaction_started = false;
        } catch (...) {
            if (transaction_started)
                storage.rollback();
            throw;
        }

        if (!m_analysis_scheduler.is_current(generation))
            return false;

        for (const auto &pboprefix: pboprefix_files)
            add_or_update_pboprefix_mapping_logging(pboprefix);
        debug_print_sqfvm_vpath_start_parameters();

        if (enumeration_complete) {
            auto deleted_files = storage.get_all<t_file>(where(c(&t_file::is_deleted) == true));
            for (const auto &file: deleted_files) {
                if (!m_analysis_scheduler.is_current(generation))
                    return false;
                delete_file(file, generation);
            }
        }

        // A fresh client has no cached empty diagnostics. Republish only persisted
        // sources that actually have a diagnostic, avoiding one notification per
        // clean file in very large cached workspaces.
        auto diagnostic_source_ids = storage.select(
                &t_diagnostic::source_file_fk,
                where(c(&t_diagnostic::is_suppressed) == false));
        std::sort(diagnostic_source_ids.begin(), diagnostic_source_ids.end());
        diagnostic_source_ids.erase(
                std::unique(diagnostic_source_ids.begin(), diagnostic_source_ids.end()),
                diagnostic_source_ids.end());
        for (const auto source_file_id: diagnostic_source_ids) {
            if (!m_analysis_scheduler.is_current(generation))
                return false;
            auto source = storage.get_optional<t_file>(source_file_id);
            if (source.has_value() && !source->is_deleted && !source->is_outdated)
                publish_diagnostics(*source, true, generation);
        }
        if (enumeration_complete
            && !database::context::operations::delete_files_flagged_with_is_deleted(
                    *m_context, context_err_log())) {
            throw std::runtime_error("Failed to remove files no longer present in the workspace.");
        }
    }

    if (!enumeration_complete) {
        window_logMessage(
                ::lsp::data::message_type::Warning,
                "Workspace discovery could not read every path; cached entries from unseen paths were preserved.");
    }
    return m_analysis_scheduler.is_current(generation);
}

void sqfvm::language_server::language_server::analyze_outdated_files(
        std::optional<analysis_scheduler::generation_t> generation) {
    // A config analysis can invalidate an SQF caller that appeared earlier in
    // the current snapshot. Re-query until the dependency updates converge,
    // while bounding pathological analyzer/invalidation cycles.
    constexpr std::size_t max_convergence_rounds = 8;
    std::vector<std::uint64_t> previous_outdated_ids;
    for (std::size_t round = 0; round < max_convergence_rounds; ++round) {
        if (!analysis_is_current(generation))
            return;
        std::vector<std::uint64_t> outdated_ids;
        {
            std::lock_guard analysis_lock(m_analyze_mutex);
            if (!m_context || !analysis_is_current(generation))
                return;
            outdated_ids = m_context->storage().select(
                    &database::tables::t_file::id_pk,
                    where(c(&database::tables::t_file::is_outdated) == true
                          and c(&database::tables::t_file::is_deleted) == false),
                    order_by(&database::tables::t_file::id_pk));
        }
        if (outdated_ids.empty())
            return;

        if (outdated_ids == previous_outdated_ids) {
            window_logMessage(
                    ::lsp::data::message_type::Warning,
                    "Workspace analysis made no progress; deferred remaining files until the next change.");
            return;
        }
        previous_outdated_ids = outdated_ids;

        for (const auto file_id: outdated_ids) {
            if (!analysis_is_current(generation))
                return;
            std::optional<database::tables::t_file> file;
            {
                std::lock_guard analysis_lock(m_analyze_mutex);
                if (!m_context || !analysis_is_current(generation))
                    return;
                file = m_context->storage().get_optional<database::tables::t_file>(file_id);
            }
            if (!file.has_value() || file->is_deleted || !file->is_outdated)
                continue;
            if (!analyse_file(*file, generation))
                return;
            std::this_thread::yield();
        }
    }

    bool has_remaining_files = false;
    {
        std::lock_guard analysis_lock(m_analyze_mutex);
        if (!m_context || !analysis_is_current(generation))
            return;
        has_remaining_files = m_context->storage().count<database::tables::t_file>(
                where(c(&database::tables::t_file::is_outdated) == true
                      and c(&database::tables::t_file::is_deleted) == false)) != 0;
    }
    if (has_remaining_files) {
        window_logMessage(
                ::lsp::data::message_type::Warning,
                "Workspace analysis did not converge after eight dependency passes; remaining files were deferred.");
    }
}

std::optional<::sqfvm::language_server::database::tables::t_file>
sqfvm::language_server::language_server::get_file_from_path(
        const std::filesystem::path &path,
        bool create_if_not_exists) {
    try {
        return m_context->db_get_file_from_path(path, create_if_not_exists);
    }
    catch (std::exception &e) {
        std::stringstream sstream;
        sstream << "Failed to insert file '" << path << "' with '" << e.what()
                << "'. Language server will not work for this file.";
        window_logMessage(::lsp::data::message_type::Error, sstream.str());
        return {};
    }
}

void sqfvm::language_server::language_server::remove_pboprefix_mapping(
        const std::filesystem::path &pboprefix) {
    m_sqfvm_factory.remove_mapping(pboprefix.parent_path().string());
}

std::string sqfvm::language_server::language_server::add_or_update_pboprefix_mapping_safe(
        const std::filesystem::path &pboprefix) {
    if (!exists(pboprefix))
        return ("File '" + pboprefix.string() + "' does not exist.");
    auto content_opt = sqf::fileio::passthrough::read_file_from_disk(pboprefix.string());
    if (!content_opt.has_value())
        return ("Failed to read file '" + pboprefix.string() + "'.");
    auto content = content_opt.value();
    m_sqfvm_factory.update_mapping(pboprefix.parent_path().string(), content);
    return {};
}

void sqfvm::language_server::language_server::add_or_update_pboprefix_mapping_logging(
        const std::filesystem::path &pboprefix) {
    auto result = add_or_update_pboprefix_mapping_safe(pboprefix);
    if (!result.empty()) {
        window_log(::lsp::data::message_type::Error, [&](auto &sstream) {
            sstream << "Failed to read '" << pboprefix << "': " << result;
        });
    }
}

void sqfvm::language_server::language_server::push_file_history(
        const ::sqfvm::language_server::database::tables::t_file &file,
        std::string contents,
        bool is_external) {
    m_context->storage().remove_all<database::tables::t_file_history>(
            where(c(&database::tables::t_file_history::file_fk) == file.id_pk
                  and c(&database::tables::t_file_history::is_external) == is_external));
    auto time_stamp = (uint64_t) std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    (void) database::context::operations::insert(
            *m_context,
            context_err_log(),
            database::tables::t_file_history{
                    .file_fk = file.id_pk,
                    .content = std::move(contents),
                    .time_stamp_created = time_stamp,
                    .is_external = is_external,
            });
}

void sqfvm::language_server::language_server::set_analysis_overlay_marker(
        const database::tables::t_file &file,
        bool used_overlay) {
    using database::tables::t_file_history;
    m_context->storage().remove_all<t_file_history>(
            where(c(&t_file_history::file_fk) == file.id_pk
                  and c(&t_file_history::is_external) == false));
    if (!used_overlay)
        return;

    m_context->storage().insert(t_file_history{
            .file_fk = file.id_pk,
            // This row is a durable provenance marker, not a content cache. Disk
            // snapshots are stored separately with is_external=true.
            .content = {},
            .time_stamp_created = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch()).count()),
            .is_external = false,
    });
}


sqfvm::language_server::language_server::language_server()
        : m_sqfvm_factory(this),
          m_analysis_scheduler([this](auto generation) { run_scheduled_analysis(generation); }) {
    m_sqfvm_factory.set_file_overlay_provider(
            [this](const auto &path) { return open_document_text(path); });
    m_analyzer_factory.set(
            ".sqf", [](
                    auto ls_path,
                    auto db_path,
                    auto &factory,
                    auto file,
                    auto text) -> std::unique_ptr<analysis::analyzer> {
                return std::make_unique<analysis::sqf_ast::sqf_ast_analyzer>(
                        db_path,
                        file,
                        factory,
                        std::move(text),
                        ls_path);
            });
    m_analyzer_factory.set(
            ".ext", [](
                    auto ls_path,
                    auto db_path,
                    auto &factory,
                    auto file,
                    auto text) -> std::unique_ptr<analysis::analyzer> {
                return std::make_unique<analysis::config_ast::config_ast_analyzer>(
                        db_path,
                        file,
                        factory,
                        std::move(text),
                        ls_path);
            });
    m_analyzer_factory.set(
            ".cpp", [](
                    auto ls_path,
                    auto db_path,
                    auto &factory,
                    auto file,
                    auto text) -> std::unique_ptr<analysis::analyzer> {
                return std::make_unique<analysis::config_ast::config_ast_analyzer>(
                        db_path,
                        file,
                        factory,
                        std::move(text),
                        ls_path);
            });
}

sqfvm::language_server::language_server::language_server(jsonrpc &&rpc)
        : server(std::move(rpc)),
          m_sqfvm_factory(this),
          m_analysis_scheduler([this](auto generation) { run_scheduled_analysis(generation); }) {
    m_sqfvm_factory.set_file_overlay_provider(
            [this](const auto &path) { return open_document_text(path); });
    m_analyzer_factory.set(
            ".sqf", [](
                    auto ls_path,
                    auto db_path,
                    auto &factory,
                    auto file,
                    auto text) -> std::unique_ptr<analysis::analyzer> {
                return std::make_unique<analysis::sqf_ast::sqf_ast_analyzer>(
                        db_path,
                        file,
                        factory,
                        std::move(text),
                        ls_path);
            });
    m_analyzer_factory.set(
            ".ext", [](
                    auto ls_path,
                    auto db_path,
                    auto &factory,
                    auto file,
                    auto text) -> std::unique_ptr<analysis::analyzer> {
                return std::make_unique<analysis::config_ast::config_ast_analyzer>(
                        db_path,
                        file,
                        factory,
                        std::move(text),
                        ls_path);
            });
    m_analyzer_factory.set(
            ".cpp", [](
                    auto ls_path,
                    auto db_path,
                    auto &factory,
                    auto file,
                    auto text) -> std::unique_ptr<analysis::analyzer> {
                return std::make_unique<analysis::config_ast::config_ast_analyzer>(
                        db_path,
                        file,
                        factory,
                        std::move(text),
                        ls_path);
            });
}

void sqfvm::language_server::language_server::add_ignored_paths(const std::filesystem::path &workspace,
                                                                 const std::filesystem::path &lsp_folder) {
    auto ignore_list = lsp_folder / "ls-ignore.txt";
    if (!exists(ignore_list)) {
        auto file = std::ofstream(ignore_list);
        file << "################################################################\n";
        file << "### This file contains a list of paths to ignore changes of. ###\n";
        file << "### The paths are relative to the workspace root.            ###\n";
        file << "### The paths are separated by newlines.                     ###\n";
        file << "### Note that this is not behaving like a .gitignore file,   ###\n";
        file << "### and you cannot invert some paths by prefixing them with  ###\n";
        file << "### a ! or use wildcards.                                    ###\n";
        file << "### Any subfolder of a path is also ignored.                 ###\n";
        file << "### Important: No leading or trailing whitespace is allowed  ###\n";
        file << "###            on any line.                                  ###\n";
        file << "### Changing anything in this file will have no effect until ###\n";
        file << "### the language server is restarted.                        ###\n";
        file << "### Keep in mind that already analyzed files will not be     ###\n";
        file << "### re-analyzed OR removed from the database.                ###\n";
        file << "################################################################\n";
        file << lsp_folder.lexically_relative(workspace).string() << "\n";
        file << ".vscode\n";
        file << ".github\n";
        file << ".git\n";
        file << ".hemtt\n";
    }
    std::ifstream file(ignore_list);
    std::string line;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty())
            continue;
        if (line[0] == '#')
            continue;
        m_ignored_paths.push_back((workspace / line).lexically_normal());
    }
}

sqfvm::language_server::language_server::~language_server() {
    m_analysis_scheduler.stop();
}

void sqfvm::language_server::language_server::on_shutdown() {
    m_analysis_scheduler.stop();
}

bool sqfvm::language_server::language_server::is_ignored_path(const std::filesystem::path &path) const {
    return std::any_of(m_ignored_paths.begin(), m_ignored_paths.end(), [&](const auto &ignored_path) {
        return path_is_same_or_descendant_of(path, ignored_path);
    });
}

bool sqfvm::language_server::language_server::supports_path(const std::filesystem::path &path) const {
    const auto extension = lowercase_ascii(path.extension().string());
    return extension == ".sqf" || extension == ".cpp" || extension == ".ext";
}

void sqfvm::language_server::language_server::register_file_watcher() {
    const auto &workspace = m_client_params.capabilities.workspace;
    if (!workspace.has_value()
        || !workspace->didChangeWatchedFiles.has_value()
        || !workspace->didChangeWatchedFiles->dynamicRegistration.value_or(false)) {
        window_logMessage(
                ::lsp::data::message_type::Warning,
                "The client cannot dynamically register watched files; external file changes may not be detected.");
        return;
    }

    nlohmann::json params = {
            {"registrations", nlohmann::json::array({
                    {
                            {"id", "sqfvm-workspace-files"},
                            {"method", "workspace/didChangeWatchedFiles"},
                            {"registerOptions", {
                                    {"watchers", nlohmann::json::array({
                                            {
                                                    {"globPattern", "**/*"},
                                                    {"kind", 7},
                                            },
                                    })},
                            }},
                    },
            })},
    };
    m_rpc.send({m_rpc.next_request_id(), "client/registerCapability", std::move(params)});
}


bool sqfvm::language_server::language_server::delete_file(const std::filesystem::path &file) {
    auto file_opt = get_file_from_path(file.string(), false);
    if (!file_opt.has_value()) {
        return false;
    }
    delete_file(file_opt.value());
    return true;
}

void sqfvm::language_server::language_server::delete_file(
        sqfvm::language_server::database::tables::t_file file,
        std::optional<analysis_scheduler::generation_t> generation) {
    using namespace sqfvm::language_server::database::tables;
    mark_related_files_as_outdated(file);
    file.is_deleted = true;
    m_context->storage().update<t_file>(file);
    m_context->storage().remove_all<t_diagnostic>(
            where(c(&t_diagnostic::file_fk) == file.id_pk
                  or c(&t_diagnostic::source_file_fk) == file.id_pk));

    auto variables = m_context->storage().get_all<t_variable>(
            where(c(&t_variable::opt_file_fk) == file.id_pk));
    for (const auto &variable: variables) {
        m_context->storage().remove_all<t_reference>(
                where(c(&t_reference::variable_fk) == variable.id_pk));
    }
    std::unordered_set<uint64_t> declared_global_variables;
    for (const auto &reference: m_context->storage().get_all<t_reference>(
            where((c(&t_reference::source_file_fk) == file.id_pk
                   or c(&t_reference::file_fk) == file.id_pk)
                  and c(&t_reference::is_declaration) == true))) {
        declared_global_variables.insert(reference.variable_fk);
    }
    m_context->storage().remove_all<t_reference>(
            where(c(&t_reference::file_fk) == file.id_pk
                  or c(&t_reference::source_file_fk) == file.id_pk));
    m_context->storage().remove_all<t_variable>(
            where(c(&t_variable::opt_file_fk) == file.id_pk));
    for (const auto variable_id: declared_global_variables) {
        const auto variable = m_context->storage().get_optional<t_variable>(variable_id);
        if (!variable.has_value() || variable->opt_file_fk.has_value())
            continue;
        const auto remaining_declarations = m_context->storage().get_all<t_reference>(
                where(c(&t_reference::variable_fk) == variable_id
                      and c(&t_reference::is_declaration) == true),
                limit(1));
        if (!remaining_declarations.empty())
            continue;
        for (const auto &reference: m_context->storage().get_all<t_reference>(
                where(c(&t_reference::variable_fk) == variable_id))) {
            auto referencing_file = m_context->storage().get_optional<t_file>(reference.source_file_fk);
            if (referencing_file.has_value() && !referencing_file->is_deleted) {
                referencing_file->is_outdated = true;
                m_context->storage().update(*referencing_file);
            }
        }
        m_context->storage().remove_all<t_reference>(
                where(c(&t_reference::variable_fk) == variable_id));
        m_context->storage().remove<t_variable>(variable_id);
    }
    m_context->storage().remove_all<t_file_history>(
            where(c(&t_file_history::file_fk) == file.id_pk));
    m_context->storage().remove_all<t_file_include>(
            where(c(&t_file_include::file_included_in_fk) == file.id_pk
                  or c(&t_file_include::file_included_fk) == file.id_pk
                  or c(&t_file_include::source_file_fk) == file.id_pk));
    m_context->storage().remove_all<t_hover>(
            where(c(&t_hover::file_fk) == file.id_pk));
    auto code_actions = m_context->storage().get_all<t_code_action>(
            where(c(&t_code_action::file_fk) == file.id_pk));
    for (const auto &code_action: code_actions) {
        m_context->storage().remove_all<t_code_action_change>(
                where(c(&t_code_action_change::code_action_fk) == code_action.id_pk));
    }
    m_context->storage().remove_all<t_code_action>(
            where(c(&t_code_action::file_fk) == file.id_pk));
    publish_diagnostics(file, true, generation);
}

void sqfvm::language_server::language_server::mark_related_files_as_outdated(
        const sqfvm::language_server::database::tables::t_file &file) {
    std::unordered_set<uint64_t> visited_file_ids;
    std::unordered_set<uint64_t> outdated_file_ids;
    std::vector<uint64_t> pending_file_ids{file.id_pk};

    while (!pending_file_ids.empty()) {
        const auto current_file_id = pending_file_ids.back();
        pending_file_ids.pop_back();
        if (!visited_file_ids.insert(current_file_id).second)
            continue;

        auto includes = m_context->storage().get_all<database::tables::t_file_include>(
                where(c(&database::tables::t_file_include::file_included_fk) == current_file_id));
        for (const auto &include: includes) {
            if (outdated_file_ids.insert(include.file_included_in_fk).second)
                pending_file_ids.push_back(include.file_included_in_fk);
        }

        auto variables = m_context->storage().get_all<database::tables::t_variable>(
                where(c(&database::tables::t_variable::opt_file_fk) == current_file_id
                      and c(&database::tables::t_variable::scope) == "missionNamespace"));
        for (const auto &variable: variables) {
            auto non_local_references = m_context->storage().get_all<database::tables::t_reference>(
                    where(c(&database::tables::t_reference::variable_fk) == variable.id_pk
                          and c(&database::tables::t_reference::file_fk) != current_file_id));
            for (const auto &reference: non_local_references)
                outdated_file_ids.insert(reference.file_fk);
        }
    }

    outdated_file_ids.erase(file.id_pk);
    // Mark all files as outdated
    for (const auto &outdated_file_id: outdated_file_ids) {
        auto outdated_file_opt = m_context->storage().get_optional<database::tables::t_file>(outdated_file_id);
        if (!outdated_file_opt.has_value())
            continue;
        auto outdated_file = outdated_file_opt.value();
        outdated_file.is_outdated = true;
        m_context->storage().update(outdated_file);
    }

}

bool sqfvm::language_server::language_server::analyse_file(
        const sqfvm::language_server::database::tables::t_file &file,
        std::optional<analysis_scheduler::generation_t> generation) {
    if (!analysis_is_current(generation))
        return false;
    std::unique_lock analysis_lock(m_analyze_mutex);
    if (!m_context || !analysis_is_current(generation))
        return false;
    if (!supports_path(file.path)) {
        if (file.is_outdated) {
            auto updated_file = file;
            updated_file.is_outdated = false;
            m_context->storage().update(updated_file);
        }
        return true;
    }

    std::set<uint64_t> previously_diagnosed_files;
    auto previous_diagnostics = m_context->storage().get_all<database::tables::t_diagnostic>(
            where(c(&database::tables::t_diagnostic::source_file_fk) == file.id_pk));
    for (const auto &diagnostic: previous_diagnostics) {
        if (diagnostic.file_fk != file.id_pk)
            previously_diagnosed_files.insert(diagnostic.file_fk);
    }

    auto overlay_content = open_document_text(file.path);
    const bool root_uses_overlay = overlay_content.has_value();
    uint64_t timestamp{};
    if (!overlay_content.has_value()) {
        std::error_code last_write_error;
        const auto file_last_write_time = last_write_time(std::filesystem::path(file.path), last_write_error);
        if (last_write_error)
            return true;
        timestamp = (uint64_t) std::chrono::duration_cast<std::chrono::milliseconds>(
#if defined(__GNUC__)
                date::clock_cast<std::chrono::system_clock>(file_last_write_time)
                        .time_since_epoch())
#else
                std::chrono::clock_cast<std::chrono::system_clock>(file_last_write_time)
                        .time_since_epoch())
#endif 
                .count();
    }
    // Create analyzer
    auto extension = lowercase_ascii(std::filesystem::path(file.path).extension().string());
    std::string content;
    if (overlay_content.has_value()) {
        content = std::move(*overlay_content);
    } else {
        auto contents = m_context->storage().get_all<sqfvm::language_server::database::tables::t_file_history>(
                where(c(&database::tables::t_file_history::file_fk) == file.id_pk
                      and c(&database::tables::t_file_history::is_external) == true),
                order_by(&database::tables::t_file_history::time_stamp_created).desc(),
                limit(1));
        if (contents.empty() || contents[0].time_stamp_created < timestamp) {
            auto file_contents = sqf::fileio::passthrough::read_file_from_disk(file.path);
            if (file_contents.has_value())
                push_file_history(file, *file_contents, true);
            else
                return true;
            content = file_contents.value();
        } else {
            content = contents[0].content;
        }
    }

    if (!analysis_is_current(generation))
        return false;

    bool file_ignored = is_ignored_path(file.path);
    if (file.is_ignored != file_ignored) {
        auto lFile = m_context->storage().get<database::tables::t_file>(file.id_pk);
        lFile.is_ignored = file_ignored;
        m_context->storage().update(lFile);
        if (file_ignored) {
            m_context->storage().remove_all<database::tables::t_diagnostic>(
                    where(c(&database::tables::t_diagnostic::file_fk) == file.id_pk
                          or c(&database::tables::t_diagnostic::source_file_fk) == file.id_pk));
        }
    }
    auto analyzer_opt = m_analyzer_factory.get(
            extension,
            m_lsp_folder,
            m_context->db_path(),
            m_sqfvm_factory,
            file,
            content);
    if (!analyzer_opt.has_value()) {
        auto updated_file = file;
        updated_file.is_outdated = false;
        m_context->storage().update(updated_file);
        return true;
    }
    try {
        if (!file_ignored) {
            // Analyzer traversal still resolves included-file paths through its own
            // database context, which can insert file rows. Keep it serialized with
            // watcher/config mutations until analysis becomes completely write-free.
            analyzer_opt.value()->analyze();
            if (!analysis_is_current(generation))
                return false;
            const bool analysis_uses_overlay = root_uses_overlay
                                               || analyzer_opt.value()->uses_file_overlay();
            set_analysis_overlay_marker(file, analysis_uses_overlay);
            // Commit can be substantial (cross-file visitor work plus row mapping),
            // so never hold the scheduler mutex across it. An edit may invalidate
            // this generation while the transaction finishes; the post-commit check
            // suppresses stale publication and the queued generation replaces it.
            analyzer_opt.value()->commit();
            if (!analysis_is_current(generation))
                return false;
            if (!analysis_uses_overlay)
                set_analysis_overlay_marker(file, false);
        } else if (file.is_outdated) {
            auto updated_file = file;
            updated_file.is_outdated = false;
            updated_file.is_ignored = true;
            m_context->storage().update(updated_file);
        }
    }
    catch (std::exception &e) {
        if (!analysis_is_current(generation))
            return false;
        if (root_uses_overlay || analyzer_opt.value()->uses_file_overlay())
            set_analysis_overlay_marker(file, true);
        std::stringstream sstream;
        sstream << "Failed to analyze '" << file.path << "': " << e.what();
        const auto record_failure = [&] {
            window_logMessage(::lsp::data::message_type::Error, sstream.str());
            m_context->storage().remove_all<database::tables::t_reference>(
                    where(c(&database::tables::t_reference::source_file_fk) == file.id_pk));
            m_context->storage().remove_all<database::tables::t_diagnostic>(
                    where(c(&database::tables::t_diagnostic::source_file_fk) == file.id_pk));
            // A failed analysis is deliberately considered current until the next
            // edit. Do not leave previously committed edits or hovers attached to
            // that current document version: file operations in particular must
            // never survive an analyzer failure.
            for (const auto &action: m_context->storage().get_all<database::tables::t_code_action>(
                    where(c(&database::tables::t_code_action::file_fk) == file.id_pk))) {
                m_context->storage().remove_all<database::tables::t_code_action_change>(
                        where(c(&database::tables::t_code_action_change::code_action_fk) == action.id_pk));
            }
            m_context->storage().remove_all<database::tables::t_code_action>(
                    where(c(&database::tables::t_code_action::file_fk) == file.id_pk));
            m_context->storage().remove_all<database::tables::t_hover>(
                    where(c(&database::tables::t_hover::file_fk) == file.id_pk));
            m_context->storage().insert(database::tables::t_diagnostic{
                    .file_fk = file.id_pk,
                    .source_file_fk = file.id_pk,
                    .severity = database::tables::t_diagnostic::error,
                    .message = sstream.str(),
                    .code = "VV-ERR",
            });
            auto failed_file = file;
            failed_file.is_outdated = false;
            m_context->storage().update(failed_file);
        };
        record_failure();
    }
    if (!analysis_is_current(generation))
        return false;
    try {
        publish_diagnostics(file, true, generation);
        for (auto diagnosed_file_id: previously_diagnosed_files) {
            if (!analysis_is_current(generation))
                return false;
            auto diagnosed_file = m_context->storage().get_optional<database::tables::t_file>(diagnosed_file_id);
            if (diagnosed_file.has_value())
                publish_diagnostics(diagnosed_file.value(), false, generation);
        }
    }
    catch (std::exception &e) {
        window_log(::lsp::data::message_type::Error, [&](auto &sstream) {
            sstream << "Failed to publish diagnostics for '" << file.path << "': " << e.what();
        });
    }
    return analysis_is_current(generation);
}

void sqfvm::language_server::language_server::publish_diagnostics(
        const sqfvm::language_server::database::tables::t_file &file,
        bool publish_sub_files,
        std::optional<analysis_scheduler::generation_t> generation) {
    if (!analysis_is_current(generation))
        return;
    auto file_diagnostics = m_context->storage().get_all<database::tables::t_diagnostic>(
            where((c(&database::tables::t_diagnostic::source_file_fk) == file.id_pk
                   or c(&database::tables::t_diagnostic::file_fk) == file.id_pk)
                  and c(&database::tables::t_diagnostic::is_suppressed) == false));
    lsp::data::publish_diagnostics_params params = {};
    params.uri = sanitize_to_uri(file.path);
    params.version = open_document_version(
            static_cast<::lsp::data::document_uri>(params.uri.full()));
    std::set<uint64_t> additional_files{};
    for (const auto &diagnostic: file_diagnostics) {
        if (diagnostic.file_fk != file.id_pk) {
            additional_files.insert(diagnostic.file_fk);
            continue;
        }
        lsp::data::diagnostics diag = {};
        diag.code = diagnostic.code;
        diag.source = "SQF-VM";
        diag.message = diagnostic.message;
        diag.range.start.line = diagnostic.line;
        diag.range.start.character = diagnostic.column;
        diag.range.end.line = diagnostic.line;
        diag.range.end.character = diagnostic.column + diagnostic.length;
        diag.severity = diagnostic.severity == database::tables::t_diagnostic::fatal
                        ? lsp::data::diagnostic_severity::Error
                        : diagnostic.severity == database::tables::t_diagnostic::error
                          ? lsp::data::diagnostic_severity::Error
                          : diagnostic.severity == database::tables::t_diagnostic::warning
                            ? lsp::data::diagnostic_severity::Warning
                            : diagnostic.severity == database::tables::t_diagnostic::info
                              ? lsp::data::diagnostic_severity::Information
                              : lsp::data::diagnostic_severity::Hint;
        if (diagnostic.code == "VV-001" || diagnostic.code == "VV-008") {
            diag.tags = std::vector<lsp::data::diagnostic_tag>{
                    lsp::data::diagnostic_tag::Unnecessary,
            };
        }
        params.diagnostics.push_back(diag);
    }
    if (generation.has_value()) {
        if (!m_analysis_scheduler.run_if_current(
                *generation,
                [&] { textDocument_publishDiagnostics(params); })) {
            return;
        }
    } else {
        textDocument_publishDiagnostics(params);
    }
    if (!publish_sub_files)
        return;
    for (auto &additional_file_id: additional_files) {
        if (!analysis_is_current(generation))
            return;
        auto additional_file = m_context->storage().get_optional<database::tables::t_file>(additional_file_id);
        if (!additional_file.has_value())
            continue;
        publish_diagnostics(additional_file.value(), false, generation);
    }
}

void sqfvm::language_server::language_server::mark_file_as_outdated(const std::filesystem::path &path) {
    auto file_opt = get_file_from_path(path.string(), true);
    if (!file_opt.has_value()) {
        return;
    }
    auto file = file_opt.value();
    bool changed = false;
    if (!file.is_outdated) {
        file.is_outdated = true;
        changed = true;
    }
    if (changed)
        m_context->storage().update(file);
}

void sqfvm::language_server::language_server::mark_all_files_as_outdated() {
    m_context->storage().update_all(set(c(&database::tables::t_file::is_outdated) = true));
}

bool sqfvm::language_server::language_server::index_deleted_path(const std::filesystem::path &path) {
    if (is_ignored_path(path) || path_is_same_or_descendant_of(path, m_lsp_folder.parent_path()))
        return false;
    if (iequal(path.filename().string(), "$PBOPREFIX$")) {
        remove_pboprefix_mapping(path);
        mark_all_files_as_outdated();
        debug_print_sqfvm_vpath_start_parameters();
        return true;
    }

    const auto normalized_path = path.lexically_normal();
    const auto pattern = escape_sql_like(normalized_path.string()) + "%";
    auto files = m_context->storage().get_all<database::tables::t_file>(
            where(like(&database::tables::t_file::path, pattern, '\\')));
    bool changed = false;
    for (const auto &file: files) {
        if (path_is_same_or_descendant_of(file.path, normalized_path)) {
            delete_file(file);
            changed = true;
        }
    }
    return changed;
}

bool sqfvm::language_server::language_server::index_created_path(const std::filesystem::path &path) {
    if (is_ignored_path(path) || path_is_same_or_descendant_of(path, m_lsp_folder.parent_path()))
        return false;
    std::error_code type_error;
    const auto is_directory = std::filesystem::is_directory(path, type_error);
    if (type_error)
        return false;
    if (is_directory) {
        std::filesystem::recursive_directory_iterator iterator(
                path,
                std::filesystem::directory_options::skip_permission_denied,
                type_error);
        const std::filesystem::recursive_directory_iterator end;
        bool changed = false;
        while (!type_error && iterator != end) {
            const auto nested_path = iterator->path().lexically_normal();
            if (iterator->is_directory(type_error) && is_ignored_path(nested_path)) {
                iterator.disable_recursion_pending();
            } else if (!type_error && iterator->is_regular_file(type_error)) {
                changed = index_created_path(nested_path) || changed;
            }
            iterator.increment(type_error);
            if (type_error) {
                iterator = end;
            }
        }
        return changed;
    }
    if (!std::filesystem::is_regular_file(path, type_error) || type_error)
        return false;
    if (iequal(path.filename().string(), "$PBOPREFIX$")) {
        add_or_update_pboprefix_mapping_logging(path);
        mark_all_files_as_outdated();
        debug_print_sqfvm_vpath_start_parameters();
        return true;
    }

    const bool is_translation_unit = supports_path(path);
    auto file_opt = get_file_from_path(path, false);
    const bool resurrected_file = file_opt.has_value() && file_opt->is_deleted;
    const bool newly_discovered_include = !file_opt.has_value()
                                              && !is_translation_unit
                                              && is_likely_include_path(path);
    if (!file_opt.has_value() && (is_translation_unit || newly_discovered_include))
        file_opt = get_file_from_path(path, true);
    if (!file_opt.has_value())
        return false;
    auto file = file_opt.value();
    file.is_deleted = false;
    file.is_outdated = is_translation_unit;
    m_context->storage().update(file);
    if (newly_discovered_include || resurrected_file) {
        // Deletion removes include edges, so a tombstoned file no longer has
        // enough dependency information to identify its former owners.
        mark_all_files_as_outdated();
    } else {
        mark_related_files_as_outdated(file);
    }
    return true;
}

bool sqfvm::language_server::language_server::index_changed_path(const std::filesystem::path &path) {
    if (is_ignored_path(path) || path_is_same_or_descendant_of(path, m_lsp_folder.parent_path()))
        return false;
    std::error_code type_error;
    if (!std::filesystem::is_regular_file(path, type_error) || type_error)
        return false;
    if (iequal(path.filename().string(), "$PBOPREFIX$")) {
        add_or_update_pboprefix_mapping_logging(path);
        mark_all_files_as_outdated();
        debug_print_sqfvm_vpath_start_parameters();
        return true;
    }

    const bool is_translation_unit = supports_path(path);
    auto file_opt = get_file_from_path(path, false);
    const bool resurrected_file = file_opt.has_value() && file_opt->is_deleted;
    const bool newly_discovered_include = !file_opt.has_value()
                                              && !is_translation_unit
                                              && is_likely_include_path(path);
    if (!file_opt.has_value() && (is_translation_unit || newly_discovered_include))
        file_opt = get_file_from_path(path, true);
    if (!file_opt.has_value())
        return false;
    auto file = file_opt.value();
    file.is_outdated = is_translation_unit;
    file.is_deleted = false;
    m_context->storage().update(file);
    if (newly_discovered_include || resurrected_file) {
        // Some watchers report atomic replacement as Changed rather than
        // Created. Treat either event as a resurrection of the tombstone.
        mark_all_files_as_outdated();
    } else {
        mark_related_files_as_outdated(file);
    }
    return true;
}

void sqfvm::language_server::language_server::ensure_git_ignore_file_exists() {
    std::filesystem::path git_ignore_path = m_lsp_folder / ".gitignore";
    auto parent_path = git_ignore_path.parent_path();
    if (!std::filesystem::exists(git_ignore_path)) {
        std::filesystem::create_directories(parent_path);
    }
    if (!std::filesystem::exists(git_ignore_path)) {
        std::ofstream file(git_ignore_path);
        file << ".gitignore" << std::endl;
        file << "sqlite3.db" << std::endl;
        file << "sqlite3.db-journal" << std::endl;
        file << "sqlite3.db-wal" << std::endl;
        file << "sqlite3.db-shm" << std::endl;
        file.close();
    }
}
