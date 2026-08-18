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

#if defined(__GNUC__)
#include <date/tz.h>
#endif

using namespace std::string_view_literals;
using namespace sqlite_orm;

namespace {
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

    std::string lowercase_ascii(std::string value) {
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char value) {
            return static_cast<char>(std::tolower(value));
        });
        return value;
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

void sqfvm::language_server::language_server::queue_document_analysis(
        const ::lsp::data::document_uri &uri,
        const std::filesystem::path &path,
        std::string text,
        std::optional<::lsp::data::integer> version,
        bool is_open) {
    const auto generation = m_analysis_scheduler.invalidate();
    {
        std::lock_guard lock(m_document_mutex);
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
    const auto uri = static_cast<::lsp::data::document_uri>(sanitize_to_uri(path.string()).full());
    std::lock_guard lock(m_document_mutex);
    auto overlay = m_document_overlays.find(uri);
    if (overlay == m_document_overlays.end() || !overlay->second.is_open)
        return std::nullopt;
    return overlay->second.text;
}

std::optional<::lsp::data::integer> sqfvm::language_server::language_server::open_document_version(
        const ::lsp::data::document_uri &uri) const {
    std::lock_guard lock(m_document_mutex);
    auto version = m_versions.find(uri);
    return version == m_versions.end()
           ? std::nullopt
           : std::optional<::lsp::data::integer>{version->second};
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
        std::vector<pending_document> pending_documents;
        {
            std::lock_guard lock(m_document_mutex);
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
                if (!supports_path(pending.path))
                    continue;
                auto file = get_file_from_path(pending.path, true);
                if (!file.has_value())
                    continue;
                file->is_outdated = true;
                file->is_deleted = false;
                m_context->storage().update(*file);
                mark_related_files_as_outdated(*file);
            }
        }

        analyze_outdated_files(generation);
        if (!m_analysis_scheduler.is_current(generation))
            return;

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
        window_logMessage(
                ::lsp::data::message_type::Error,
                std::string("Scheduled analysis failed: ") + e.what());
    } catch (...) {
        window_logMessage(::lsp::data::message_type::Error, "Scheduled analysis failed with an unknown error.");
    }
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
        std::vector<database::tables::t_file> outdated_files;
        {
            std::lock_guard analysis_lock(m_analyze_mutex);
            if (!m_context || !analysis_is_current(generation))
                return;
            if (!database::context::operations::for_each_file_outdated_and_not_deleted(
                    *m_context,
                    context_err_log(),
                    [&](auto &file) {
                        outdated_files.push_back(file);
                        return false;
                    })) {
                return;
            }
        }
        if (outdated_files.empty())
            return;

        std::sort(outdated_files.begin(), outdated_files.end(), [](const auto &left, const auto &right) {
            return left.id_pk < right.id_pk;
        });
        std::vector<std::uint64_t> outdated_ids;
        outdated_ids.reserve(outdated_files.size());
        std::transform(
                outdated_files.begin(), outdated_files.end(), std::back_inserter(outdated_ids),
                [](const auto &file) { return file.id_pk; });
        if (outdated_ids == previous_outdated_ids) {
            window_logMessage(
                    ::lsp::data::message_type::Warning,
                    "Workspace analysis made no progress; deferred remaining files until the next change.");
            return;
        }
        previous_outdated_ids = std::move(outdated_ids);

        for (const auto &file: outdated_files) {
            if (!analysis_is_current(generation))
                return;
            {
                // Serialize one file at a time so queries can observe the last
                // committed snapshot between files during a large reindex.
                std::lock_guard analysis_lock(m_analyze_mutex);
                if (!analysis_is_current(generation) || !analyse_file(file, generation))
                    return;
            }
            std::this_thread::yield();
        }
    }

    bool has_remaining_files = false;
    {
        std::lock_guard analysis_lock(m_analyze_mutex);
        if (!m_context || !analysis_is_current(generation))
            return;
        if (!database::context::operations::for_each_file_outdated_and_not_deleted(
                *m_context,
                context_err_log(),
                [&](const auto &) {
                    has_remaining_files = true;
                    return true;
                })) {
            return;
        }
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
            where(c(&database::tables::t_file_history::file_fk) == file.id_pk));
    auto time_stamp = (uint64_t) std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    auto _ = database::context::operations::insert(
            *m_context,
            context_err_log(),
            database::tables::t_file_history{
                    .file_fk = file.id_pk,
                    .content = std::move(contents),
                    .time_stamp_created = time_stamp,
                    .is_external = is_external,
            });
}


sqfvm::language_server::language_server::language_server()
        : m_sqfvm_factory(this),
          m_analysis_scheduler([this](auto generation) { run_scheduled_analysis(generation); }) {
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

void sqfvm::language_server::language_server::delete_file(sqfvm::language_server::database::tables::t_file file) {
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
    publish_diagnostics(file);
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
                where(c(&database::tables::t_file_history::file_fk) == file.id_pk),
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
    window_log(::lsp::data::message_type::Log, [&](auto &sstream) {
        sstream << "Analyzing '" << file.path << "'";
    });

    try {
        if (!file_ignored) {
            analyzer_opt.value()->analyze();
            if (!analysis_is_current(generation))
                return false;
            if (generation.has_value()) {
                // The generation check and database commit are one linearized
                // operation. A didChange that invalidates this generation cannot
                // slip between the check and a stale SQLite write.
                if (!m_analysis_scheduler.run_if_current(
                        *generation,
                        [&] { analyzer_opt.value()->commit(); })) {
                    return false;
                }
            } else {
                analyzer_opt.value()->commit();
            }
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
        if (generation.has_value()) {
            if (!m_analysis_scheduler.run_if_current(*generation, record_failure))
                return false;
        } else {
            record_failure();
        }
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

    auto file_opt = get_file_from_path(path, supports_path(path));
    if (!file_opt.has_value())
        return false;
    auto file = file_opt.value();
    file.is_deleted = false;
    file.is_outdated = supports_path(path);
    m_context->storage().update(file);
    mark_related_files_as_outdated(file);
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

    auto file_opt = get_file_from_path(path.string(), supports_path(path));
    if (!file_opt.has_value())
        return false;
    auto file = file_opt.value();
    file.is_outdated = supports_path(path);
    file.is_deleted = false;
    m_context->storage().update(file);
    mark_related_files_as_outdated(file);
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
