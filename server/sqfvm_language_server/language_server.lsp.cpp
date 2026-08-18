#include "language_server.hpp"
#include "util.hpp"

#include "analysis/sqf_ast/sqf_ast_analyzer.hpp"


#include <string_view>
#include <cctype>
#include <fstream>
#include <utility>
#include <vector>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#if defined(__GNUC__)
#include <date/tz.h>
#endif
using namespace std::string_view_literals;
using namespace sqlite_orm;

void sqfvm::language_server::language_server::after_initialize(const ::lsp::data::initialize_params &params) {
    std::vector<std::filesystem::path> workspace_paths;
    if (params.workspace_folders.has_value()) {
        for (const auto &workspace_folder: params.workspace_folders.value()) {
            auto uri_path = file_uri_to_path(workspace_folder.uri);
            if (!uri_path.has_value())
                continue;
            auto workspace_path = std::filesystem::absolute(*uri_path).lexically_normal();
            if (std::find(workspace_paths.begin(), workspace_paths.end(), workspace_path) == workspace_paths.end())
                workspace_paths.push_back(std::move(workspace_path));
        }
    }
    if (workspace_paths.empty() && params.rootUri.has_value()) {
        auto uri_path = file_uri_to_path(*params.rootUri);
        if (uri_path.has_value())
            workspace_paths.push_back(std::filesystem::absolute(*uri_path).lexically_normal());
    }
    if (workspace_paths.empty()) {
        window_logMessage(
                ::lsp::data::message_type::Warning,
                "No workspace folder was supplied; workspace analysis is disabled.");
        return;
    }

    const auto &primary_workspace = workspace_paths.front();
    m_lsp_folder = primary_workspace / ".vscode"sv / "sqfvm-lsp";
    m_db_path = m_lsp_folder / "sqlite3.db";
    ensure_git_ignore_file_exists();
    m_context = std::make_shared<database::context>(m_db_path);
    m_context->migrate();
    m_ignored_paths.clear();
    for (const auto &workspace_path: workspace_paths) {
        m_sqfvm_factory.add_mapping(workspace_path.string(), "");
        add_ignored_paths(workspace_path, m_lsp_folder);
    }
    // Handle SQLite3 database
    if (!m_context->good()) {
        std::stringstream sstream;
        sstream << "Failed to open SQLite3 database '" << m_db_path << "': " << m_context->error()
                << ". Language server will not work.";
        window_logMessage(::lsp::data::message_type::Error, sstream.str());
        return;
    } else {
        std::stringstream sstream;
        sstream << "Opened SQLite3 database at '" << m_db_path << "'.";
        window_logMessage(::lsp::data::message_type::Log, sstream.str());
    }

    // Unsaved editor snapshots are process-local state. If the previous server stopped
    // unexpectedly, discard them and reload those files from disk during this scan.
    try {
        auto internal_file_ids = m_context->storage().select(
                &database::tables::t_file_history::file_fk,
                where(c(&database::tables::t_file_history::is_external) == false));
        std::unordered_set<uint64_t> unique_file_ids(internal_file_ids.begin(), internal_file_ids.end());
        m_context->storage().remove_all<database::tables::t_file_history>(
                where(c(&database::tables::t_file_history::is_external) == false));
        for (const auto file_id: unique_file_ids) {
            auto file = m_context->storage().get_optional<database::tables::t_file>(file_id);
            if (!file.has_value())
                continue;
            file->is_outdated = true;
            m_context->storage().update(*file);
        }
    } catch (const std::exception &e) {
        window_logMessage(
                ::lsp::data::message_type::Warning,
                std::string("Failed to discard stale editor snapshots: ") + e.what());
    }

    log_sqlite_migration_report();

    // Mark all files as deleted, so we can remove them later if they are not in the workspace anymore
    if (!database::context::operations::mark_all_files_as_deleted(*m_context, context_err_log()))
        return;

    const auto dependency_path_key = [](const std::filesystem::path &path) {
        auto key = path.lexically_normal().string();
#if defined(_WIN32)
        std::transform(key.begin(), key.end(), key.begin(), [](unsigned char character) {
            return static_cast<char>(std::tolower(character));
        });
#endif
        return key;
    };
    std::unordered_set<std::string> known_dependency_paths;
    std::unordered_set<uint64_t> dependency_file_ids;
    for (const auto &include: m_context->storage().get_all<database::tables::t_file_include>()) {
        dependency_file_ids.insert(include.file_included_fk);
        dependency_file_ids.insert(include.file_included_in_fk);
        dependency_file_ids.insert(include.source_file_fk);
    }
    for (const auto file_id: dependency_file_ids) {
        auto file = m_context->storage().get_optional<database::tables::t_file>(file_id);
        if (file.has_value() && !supports_path(file->path))
            known_dependency_paths.insert(dependency_path_key(file->path));
    }

    // Mark all files according to their state (deleted, outdated)
    for (const auto &workspace_path: workspace_paths) {
        std::error_code iterator_error;
        std::filesystem::recursive_directory_iterator iter(
                workspace_path,
                std::filesystem::directory_options::skip_permission_denied,
                iterator_error);
        const std::filesystem::recursive_directory_iterator iter_end;
        const auto advance_iterator = [&]() {
            iterator_error.clear();
            iter.increment(iterator_error);
            if (iterator_error)
                iter = iter_end;
        };
        while (iter != iter_end) {
            auto file_path = iter->path().lexically_normal();
            std::error_code entry_error;
            const auto is_directory = iter->is_directory(entry_error);
            if (is_ignored_path(file_path)) {
                if (!entry_error && is_directory)
                    iter.disable_recursion_pending();
            } else if (!entry_error && !is_directory && supports_path(file_path)) {
                auto file_last_write_time = iter->last_write_time(entry_error);
                if (entry_error) {
                    advance_iterator();
                    continue;
                }
                uint64_t timestamp = (uint64_t) std::chrono::duration_cast<std::chrono::milliseconds>(
#if defined(__GNUC__)
                        date::clock_cast<std::chrono::system_clock>(file_last_write_time).time_since_epoch())
                        .count();
#else
                        std::chrono::clock_cast<std::chrono::system_clock>(file_last_write_time).time_since_epoch())
                        .count();
#endif
                auto [op_success, file] = database::context::operations::find_file_by_path(*m_context,
                                                                                           context_err_log(),
                                                                                           file_path);
                if (!op_success) {
                    advance_iterator();
                    continue;
                }

                if (file.has_value()) {
                    file->is_deleted = false;
                    file->is_outdated = file->is_outdated || file->last_changed < timestamp;
                    file->last_changed = timestamp;
                    if (!database::context::operations::update(*m_context, context_err_log(), *file)) {
                        advance_iterator();
                        continue;
                    }
                    if (file->is_outdated) {
                        auto file_contents = sqf::fileio::passthrough::read_file_from_disk(file_path.string());
                        if (file_contents.has_value())
                            push_file_history(*file, *file_contents, true);
                    }
                } else {
                    database::tables::t_file f;
                    f.path = file_path.string();
                    f.last_changed = timestamp;
                    f.is_deleted = false;
                    f.is_outdated = true;
                    if (!database::context::operations::insert(*m_context, context_err_log(), f)) {
                        advance_iterator();
                        continue;
                    }
                }
            } else if (!entry_error && !is_directory && file_path.filename() == "$PBOPREFIX$") {
                add_or_update_pboprefix_mapping_logging(file_path);
            } else if (!entry_error && !is_directory
                       && known_dependency_paths.contains(dependency_path_key(file_path))) {
                // Non-translation-unit files can still be preprocessor dependencies. Keep
                // existing dependency rows alive without indexing arbitrary workspace files.
                auto [op_success, file] = database::context::operations::find_file_by_path(
                        *m_context, context_err_log(), file_path);
                if (!op_success) {
                    advance_iterator();
                    continue;
                }
                if (file.has_value()) {
                    auto file_last_write_time = iter->last_write_time(entry_error);
                    if (!entry_error) {
                        const uint64_t timestamp = (uint64_t) std::chrono::duration_cast<std::chrono::milliseconds>(
#if defined(__GNUC__)
                                date::clock_cast<std::chrono::system_clock>(file_last_write_time).time_since_epoch())
                                .count();
#else
                                std::chrono::clock_cast<std::chrono::system_clock>(file_last_write_time).time_since_epoch())
                                .count();
#endif
                        const bool changed = file->last_changed < timestamp;
                        file->last_changed = timestamp;
                        file->is_deleted = false;
                        file->is_outdated = false;
                        if (!database::context::operations::update(*m_context, context_err_log(), *file)) {
                            advance_iterator();
                            continue;
                        }
                        if (changed)
                            mark_related_files_as_outdated(*file);
                    }
                }
            }
            advance_iterator();
        }
    }
    debug_print_sqfvm_vpath_start_parameters();

    // Clean dependent rows and invalidate includers before the analysis pass. The
    // final table deletion below can then remove the file row without leaving orphans.
    auto deleted_files = m_context->storage().get_all<database::tables::t_file>(
            where(c(&database::tables::t_file::is_deleted) == true));
    for (const auto &file: deleted_files)
        delete_file(file);

    if (!database::context::operations::for_each_file_not_outdated(
            *m_context,
            context_err_log(),
            [&](auto &file) {
                publish_diagnostics(file);
                return false;
            }))
        return;

    if (!database::context::operations::delete_files_flagged_with_is_deleted(*m_context, context_err_log()))
        return;

    schedule_analysis();
}

void sqfvm::language_server::language_server::on_initialized() {
    if (m_context)
        register_file_watcher();
}

void sqfvm::language_server::language_server::on_workspace_didChangeConfiguration(
        const ::lsp::data::did_change_configuration_params &params) {
    std::lock_guard<std::mutex> lock(m_analyze_mutex);
    // Path mappings
    m_sqfvm_factory.clear_workspace_mappings();
    if (params.settings.has_value() && params.settings->contains("sqfVmLanguageServer")) {
        auto settings = params.settings.value()["sqfVmLanguageServer"];
        if (settings.is_object() && settings.contains("Executable")) {
            auto executable = settings["Executable"];
            if (executable.is_object() && executable.contains("PathMappings")) {
                auto path_mappings = executable["PathMappings"];
                if (path_mappings.is_array()) {
                    for (auto &mapping: path_mappings) {
                        if (mapping.is_object() && mapping.contains("physical") && mapping.contains("virtual")) {
                            auto physical = mapping["physical"];
                            auto virtual_ = mapping["virtual"];
                            if (physical.is_string() && virtual_.is_string()) {
                                m_sqfvm_factory.add_mapping(physical, virtual_, true);
                            }
                        }
                    }
                }
            }
        }
    }
    if (m_context) {
        mark_all_files_as_outdated();
        schedule_analysis();
    }
}

void sqfvm::language_server::language_server::on_workspace_didChangeWatchedFiles(
        const ::lsp::data::did_change_watched_files_params &params) {
    if (!m_context)
        return;

    std::lock_guard<std::mutex> lock(m_analyze_mutex);
    using sequenced_change = std::pair<size_t, ::lsp::data::file_change_type>;
    std::unordered_map<std::filesystem::path, sequenced_change> latest_changes;
    size_t sequence = 0;
    for (const auto &change: params.changes) {
        auto path = file_uri_to_path(change.uri);
        if (path.has_value())
            latest_changes[*path] = {sequence, change.type};
        ++sequence;
    }

    std::vector<std::pair<std::filesystem::path, sequenced_change>> coalesced_changes(
            latest_changes.begin(), latest_changes.end());
    std::sort(coalesced_changes.begin(), coalesced_changes.end(), [](const auto &left, const auto &right) {
        return left.second.first < right.second.first;
    });

    bool analysis_needed = false;
    for (const auto &[path, change]: coalesced_changes) {
        const auto type = change.second;
        switch (type) {
            case ::lsp::data::file_change_type::Created:
                analysis_needed = index_created_path(path) || analysis_needed;
                break;
            case ::lsp::data::file_change_type::Changed:
                analysis_needed = index_changed_path(path) || analysis_needed;
                break;
            case ::lsp::data::file_change_type::Deleted:
                analysis_needed = index_deleted_path(path) || analysis_needed;
                break;
        }
    }
    if (analysis_needed)
        schedule_analysis();
}

std::optional<std::vector<lsp::data::location>>
sqfvm::language_server::language_server::on_textDocument_definition(
        const lsp::data::definition_params &params) {
    if (!m_context)
        return std::nullopt;
    auto path = file_uri_to_path(params.text_document.uri);
    if (!path.has_value())
        return std::nullopt;

    std::lock_guard<std::mutex> analysis_lock(m_analyze_mutex);
    auto [file_ok, file] = database::context::operations::find_file_by_path(
            *m_context, context_err_log(), *path);
    if (!file_ok || !file.has_value())
        return std::nullopt;
    auto [references_ok, references] = database::context::operations::find_all_references_by_file_and_line(
            *m_context, context_err_log(), *file, params.position.line + 1, true);
    if (!references_ok)
        return std::nullopt;

    std::optional<uint64_t> variable_id;
    for (const auto &reference: references) {
        if (reference.column > params.position.character
            || reference.column + reference.length <= params.position.character)
            continue;
        variable_id = reference.variable_fk;
        break;
    }
    if (!variable_id.has_value())
        return std::nullopt;

    const auto declarations = m_context->storage().get_all<database::tables::t_reference>(
            where(c(&database::tables::t_reference::variable_fk) == *variable_id
                  and c(&database::tables::t_reference::is_declaration) == true));
    std::vector<lsp::data::location> locations;
    locations.reserve(declarations.size());
    for (const auto &declaration: declarations) {
        auto [declaration_file_ok, declaration_file] = database::context::operations::find_file_by_id(
                *m_context, context_err_log(), declaration.file_fk);
        if (!declaration_file_ok || !declaration_file.has_value())
            continue;
        locations.push_back({
                .uri = sanitize_to_uri(declaration_file->path),
                .range = {
                        .start = {
                                .line = declaration.line == 0 ? 0 : declaration.line - 1,
                                .character = declaration.column,
                        },
                        .end = {
                                .line = declaration.line == 0 ? 0 : declaration.line - 1,
                                .character = declaration.column + declaration.length,
                        },
                },
        });
    }
    return locations;
}

std::optional<std::vector<lsp::data::location>> sqfvm::language_server::language_server::on_textDocument_references(
        const lsp::data::references_params &params) {
    if (!m_context)
        return std::nullopt;
    auto path = file_uri_to_path(params.textDocument.uri);
    if (!path.has_value())
        return std::nullopt;
    // sqlite_orm's connection is not safe to use concurrently with the
    // analysis worker. Keep every request-side database read behind the same
    // mutex as analysis writes.
    std::lock_guard<std::mutex> analysis_lock(m_analyze_mutex);
    auto [op_success1, file] = database::context::operations::find_file_by_path(*m_context, context_err_log(), *path);
    if (!op_success1 || !file.has_value())
        return std::nullopt;
    auto [op_success2, references] = database::context::operations::find_all_references_by_file_and_line(
            *m_context,
            context_err_log(),
            file.value(),
            params.position.line + 1,
            true);
    if (!op_success2 || references.empty())
        return std::nullopt;
    std::optional<uint64_t> variable_id_opt;
    for (auto &reference: references) {
        if (reference.column > params.position.character
            || reference.column + reference.length <= params.position.character)
            continue;
        variable_id_opt = reference.variable_fk;
        break;
    }
    if (!variable_id_opt.has_value())
        return std::nullopt;
    auto variable_id = variable_id_opt.value();
    auto [op_success3, variable_references] = database::context::operations::get_all_variables_of_variable(
            *m_context,
            context_err_log(),
            variable_id);
    if (!op_success3 || variable_references.empty())
        return std::nullopt;
    std::vector<lsp::data::location> locations;
    for (const auto &reference: variable_references) {
        if (!params.context.includeDeclaration && reference.is_declaration)
            continue;
        auto [op_success4, file_opt] = database::context::operations::find_file_by_id(
                *m_context,
                context_err_log(),
                reference.file_fk);
        if (!op_success4 || !file_opt.has_value())
            continue;
        auto file_uri = sanitize_to_uri(file_opt->path);
        locations.emplace_back(lsp::data::location{
                .uri = file_uri,
                .range = lsp::data::range{
                        .start = lsp::data::position{
                                .line = reference.line - 1,
                                .character = reference.column
                        },
                        .end = lsp::data::position{
                                .line = reference.line - 1,
                                .character = reference.column + reference.length
                        }
                },
        });
    }
    return {locations};
}

void sqfvm::language_server::language_server::on_textDocument_didOpen(
        const lsp::data::did_open_text_document_params &params) {
    if (!m_context)
        return;
    auto path = file_uri_to_path(params.text_document.uri);
    if (!path.has_value() || !supports_path(*path))
        return;
    const auto uri = static_cast<::lsp::data::document_uri>(sanitize_to_uri(path->string()).full());
    queue_document_analysis(uri, *path, params.text_document.text, params.text_document.version, true);
}

void sqfvm::language_server::language_server::on_textDocument_didChange(
        const ::lsp::data::did_change_text_document_params &params) {
    if (!m_context || params.content_changes.empty())
        return;
    auto path_opt = file_uri_to_path(params.text_document.uri);
    if (!path_opt.has_value())
        return;
    const auto &path = *path_opt;

    if (iequal(path.filename().string(), "$PBOPREFIX$")) {
        // We intentionally ignore the results here to delay the update of the mapping until the user saves the file
        window_log(::lsp::data::message_type::Info, [&](auto &sstream) {
            sstream << "Detected change in '"
                    << path
                    << "'. Language server will update the mapping when the file is saved.";
        });
    } else if (supports_path(path)) {
        const auto uri = static_cast<::lsp::data::document_uri>(sanitize_to_uri(path.string()).full());
        queue_document_analysis(
                uri,
                path,
                params.content_changes.back().text,
                params.text_document.version,
                true);
    }
}

void sqfvm::language_server::language_server::on_textDocument_didSave(
        const ::lsp::data::did_save_text_document_params &params) {
    if (!m_context)
        return;
    auto path = file_uri_to_path(params.text_document.uri);
    if (!path.has_value())
        return;

    if (iequal(path->filename().string(), "$PBOPREFIX$")) {
        std::lock_guard<std::mutex> lock(m_analyze_mutex);
        add_or_update_pboprefix_mapping_logging(*path);
        mark_all_files_as_outdated();
        schedule_analysis();
        return;
    }
    if (!supports_path(*path))
        return;

    auto content = params.text;
    if (!content.has_value())
        content = open_document_text(*path);
    if (!content.has_value())
        content = sqf::fileio::passthrough::read_file_from_disk(path->string());
    if (!content.has_value())
        return;
    const auto uri = static_cast<::lsp::data::document_uri>(sanitize_to_uri(path->string()).full());
    queue_document_analysis(uri, *path, std::move(*content), open_document_version(uri), true);
}

void sqfvm::language_server::language_server::on_textDocument_didClose(
        const ::lsp::data::did_close_text_document_params &params) {
    if (!m_context)
        return;
    auto path = file_uri_to_path(params.text_document.uri);
    if (!path.has_value() || !supports_path(*path))
        return;
    const auto uri = static_cast<::lsp::data::document_uri>(sanitize_to_uri(path->string()).full());
    queue_document_analysis(uri, *path, {}, std::nullopt, false);
}

std::optional<std::vector<::lsp::data::folding_range>>
sqfvm::language_server::language_server::on_textDocument_foldingRange(
        const ::lsp::data::folding_range_params &params) {
    return {};
}

std::optional<::lsp::data::completion_list> sqfvm::language_server::language_server::on_textDocument_completion(
        const ::lsp::data::completion_params &params) {
    if (!m_context)
        return std::nullopt;

    constexpr std::size_t maximum_cfg_function_items = 5000;
    std::lock_guard<std::mutex> analysis_lock(m_analyze_mutex);
    auto config_sources = m_context->storage().get_all<database::tables::t_file>(
            where(c(&database::tables::t_file::is_deleted) == false
                  and (like(&database::tables::t_file::path, "%.cpp")
                       or like(&database::tables::t_file::path, "%.ext"))));

    std::unordered_set<uint64_t> seen_variables;
    std::vector<::lsp::data::completion_item> items;
    items.reserve(std::min(config_sources.size() * 8, maximum_cfg_function_items));
    bool incomplete = false;
    std::size_t inspected_declarations = 0;
    for (const auto &source: config_sources) {
        const auto remaining = maximum_cfg_function_items - inspected_declarations;
        auto declarations = m_context->storage().get_all<database::tables::t_reference>(
                where(c(&database::tables::t_reference::source_file_fk) == source.id_pk
                      and c(&database::tables::t_reference::is_declaration) == true
                      and c(&database::tables::t_reference::access)
                          == database::tables::t_reference::access_flags::set
                      and c(&database::tables::t_reference::types)
                          == database::tables::t_reference::type_flags::code),
                limit(remaining + 1));
        if (declarations.size() > remaining) {
            declarations.resize(remaining);
            incomplete = true;
        }
        inspected_declarations += declarations.size();

        for (const auto &declaration: declarations) {
            if (!seen_variables.insert(declaration.variable_fk).second)
                continue;
            const auto variable = m_context->storage().get_optional<database::tables::t_variable>(
                    declaration.variable_fk);
            if (!variable.has_value())
                continue;
            items.push_back({
                    .label = variable->variable_name,
                    .kind = static_cast<std::size_t>(lsp::data::completion_item_kind::Function),
                    .detail = "Arma CfgFunctions function",
            });
        }
        if (inspected_declarations == maximum_cfg_function_items) {
            incomplete = incomplete || &source != &config_sources.back();
            break;
        }
    }

    std::sort(items.begin(), items.end(), [](const auto &left, const auto &right) {
        return left.label < right.label;
    });
    return lsp::data::completion_list{
            .isIncomplete = incomplete,
            .items = std::move(items),
    };
}

::lsp::data::initialize_result sqfvm::language_server::language_server::on_initialize(
        const lsp::data::initialize_params &params) {
    m_client_params = params;
    ::lsp::data::initialize_result res;
    res.serverInfo = ::lsp::data::initialize_result::server_info{};
    res.serverInfo->name = "SQF-VM Language Server";
    res.serverInfo->version = std::string(g_GIT_SHA1);
    res.capabilities.textDocumentSync = ::lsp::data::initialize_result::server_capabilities::text_document_sync_options{};
    res.capabilities.textDocumentSync->change = ::lsp::data::text_document_sync_kind::Full;
    res.capabilities.textDocumentSync->openClose = true;
    res.capabilities.textDocumentSync->save = ::lsp::data::initialize_result::server_capabilities::text_document_sync_options::SaveOptions{};
    res.capabilities.textDocumentSync->save->includeText = true;
    res.capabilities.textDocumentSync->willSave = false;
    // res.capabilities.foldingRangeProvider = ::lsp::data::initialize_result::server_capabilities::folding_range_registration_options{};
    // res.capabilities.foldingRangeProvider->documentSelector = ::lsp::data::document_filter{};
    // res.capabilities.foldingRangeProvider->documentSelector->language = "sqf";
    res.capabilities.completionProvider = lsp::data::initialize_result::server_capabilities::completion_options{.resolveProvider = false};
    res.capabilities.definitionProvider =
            lsp::data::initialize_result::server_capabilities::definition_options{.workDoneProgress = false};
    res.capabilities.referencesProvider = lsp::data::initialize_result::server_capabilities::reference_options{.workDoneProgress = false};
    res.capabilities.codeActionProvider = lsp::data::initialize_result::server_capabilities::code_action_options{
            .codeActionKinds = {std::vector<lsp::data::code_action_kind>{
                    lsp::data::code_action_kind::QuickFix,
                    lsp::data::code_action_kind::Refactor,
                    lsp::data::code_action_kind::RefactorExtract,
                    lsp::data::code_action_kind::RefactorInline,
                    lsp::data::code_action_kind::Source,
                    lsp::data::code_action_kind::RefactorRewrite,
            }}
    };
    res.capabilities.hoverProvider = lsp::data::initialize_result::server_capabilities::hover_options{.workDoneProgress = false};
    res.capabilities.inlayHintProvider = lsp::data::initialize_result::server_capabilities::inlay_hint_options{.work_done_progress = false, .resolve_provider = false};

    return res;
}


std::optional<std::vector<lsp::data::inlay_hint>>
sqfvm::language_server::language_server::on_textDocument_inlayHint(const lsp::data::inlay_hint_params &params) {
    if (!m_context)
        return std::nullopt;
    using database::tables::t_reference;
    auto line_start = params.range.start.line + 1;
    auto line_end = params.range.end.line + 1;
    auto column_start = params.range.start.character;
    auto column_end = params.range.end.character;
    auto path_opt = file_uri_to_path(params.text_document.uri);
    if (!path_opt.has_value())
        return std::nullopt;
    std::lock_guard<std::mutex> analysis_lock(m_analyze_mutex);
    const auto &path = *path_opt;
    auto file_opt = get_file_from_path(path.string(), false);
    if (!file_opt.has_value())
        return std::nullopt;
    auto file = file_opt.value();
    auto references_in_range = m_context->storage().get_all<database::tables::t_reference>(
            where(c(&database::tables::t_reference::file_fk) == file.id_pk
                  and c(&database::tables::t_reference::line) >= line_start
                  and c(&database::tables::t_reference::line) <= line_end
                  and (c(&database::tables::t_reference::line) != line_start
                       or c(&database::tables::t_reference::column) >= column_start)
                  and (c(&database::tables::t_reference::line) != line_end
                       or c(&database::tables::t_reference::column) <= column_end)));
    std::unordered_map<uint64_t, std::vector<database::tables::t_reference>> variable_map{};
    for (auto &reference: references_in_range) {
        if (reference.is_magic_variable)
            continue;
        variable_map[reference.variable_fk].push_back(reference);
    }
    std::unordered_map<uint64_t, std::string> variable_types_string{};
    std::stringstream sstream;
    for (auto &[variable_id, references]: variable_map) {
        sstream.str("");
        sstream << ": ";
        auto variable = m_context->storage().get<database::tables::t_variable>(variable_id);
        if (!variable.opt_file_fk.has_value()) {
            sstream << "ERROR";
        } else {
            t_reference::type_flags final_type = t_reference::type_flags::none;
            for (auto &reference: references) {
                if (final_type == t_reference::type_flags::any || final_type == t_reference::type_flags::all) {
                    break;
                }
                final_type = final_type | reference.types;
            }
            if (final_type == t_reference::type_flags::none
                || final_type == t_reference::type_flags::all
                || final_type == t_reference::type_flags::any) {
                // ToDo: Track this properly, allowing for not always having "any" as type
                continue; // Skip for now to prevent any from being reported
                sstream << "any";
            } else {
                bool flag = false;
                if ((final_type & t_reference::type_flags::code) == t_reference::type_flags::code) {
                    sstream << (!flag ? "code" : ", code");
                    flag = true;
                }
                if ((final_type & t_reference::type_flags::scalar) == t_reference::type_flags::scalar) {
                    sstream << (!flag ? "scalar" : ", scalar");
                    flag = true;
                }
                if ((final_type & t_reference::type_flags::boolean) == t_reference::type_flags::boolean) {
                    sstream << (!flag ? "boolean" : ", boolean");
                    flag = true;
                }
                if ((final_type & t_reference::type_flags::object) == t_reference::type_flags::object) {
                    sstream << (!flag ? "object" : ", object");
                    flag = true;
                }
                if ((final_type & t_reference::type_flags::hashmap) == t_reference::type_flags::hashmap) {
                    sstream << (!flag ? "hashmap" : ", hashmap");
                    flag = true;
                }
                if ((final_type & t_reference::type_flags::array) == t_reference::type_flags::array) {
                    sstream << (!flag ? "array" : ", array");
                    flag = true;
                }
                if ((final_type & t_reference::type_flags::string) == t_reference::type_flags::string) {
                    sstream << (!flag ? "string" : ", string");
                    flag = true;
                }
                if ((final_type & t_reference::type_flags::nil) == t_reference::type_flags::nil) {
                    sstream << (!flag ? "nil" : ", nil");
                    flag = true;
                }
            }
        }
        variable_types_string[variable_id] = sstream.str();
    }
    std::vector<lsp::data::inlay_hint> hints{};
    for (auto &[variable_id, references]: variable_map) {
        auto variable = m_context->storage().get<database::tables::t_variable>(variable_id);
        if (!variable.opt_file_fk.has_value())
            continue;
        auto variable_type = variable_types_string[variable_id];
        for (auto &reference: references) {
            if (line_start > reference.line || reference.line > line_end)
                continue;
            if (line_start == reference.line && reference.column < column_start)
                continue;
            if (line_end == reference.line && reference.column > column_end)
                continue;

            hints.push_back(lsp::data::inlay_hint{
                    .position = lsp::data::position{
                            .line = reference.line - 1,
                            .character = reference.column + reference.length,
                    },
                    .label = {
                            // lsp::data::inlay_hint_label_part{.value = variable.variable_name},
                            lsp::data::inlay_hint_label_part{.value = variable_type}
                    },
                    .kind = lsp::data::inlay_hint_kind::Type,
            });
        }
    }
    return hints;
}

void sqfvm::language_server::language_server::debug_print_sqfvm_vpath_start_parameters() {
    window_log(lsp::data::message_type::Log, [&](auto& sstream) {
        sstream << "SQF-VM VPath start parameters: ";
        for (auto& [physical, virtual_]: m_sqfvm_factory.get_mappings()) {
            if (physical.empty() || virtual_.empty())
                continue;
            sstream << " -v \"" << physical << "|" << virtual_ << "\"";
        }
    });
}
std::optional<std::vector<std::variant<lsp::data::command, lsp::data::code_action>>>
sqfvm::language_server::language_server::on_textDocument_codeAction(const lsp::data::code_action_params &params) {
    if (!m_context)
        return std::nullopt;
    using namespace lsp::data;
    using namespace database::tables;
    using namespace std::string_literals;
    auto path_opt = file_uri_to_path(params.textDocument.uri);
    if (!path_opt.has_value())
        return std::nullopt;
    std::lock_guard<std::mutex> analysis_lock(m_analyze_mutex);
    const auto &path = *path_opt;
    auto file_opt = get_file_from_path(path.string(), false);
    if (!file_opt.has_value())
        return std::nullopt;
    auto file = file_opt.value();

    std::vector<std::variant<lsp::data::command, lsp::data::code_action>> out_data{};

    {
        // Get code actions and their corresponding changes from database
        auto code_actions = m_context->storage().get_all<t_code_action>(
                where(c(&t_code_action::file_fk) == file.id_pk));
        const auto position_less_equal = [](uint64_t left_line,
                                            uint64_t left_column,
                                            uint64_t right_line,
                                            uint64_t right_column) {
            return left_line < right_line
                   || (left_line == right_line && left_column <= right_column);
        };
        for (const auto &code_action: code_actions) {
            std::vector<std::variant<text_document_edit, create_file, rename_file, lsp::data::delete_file>> out_changes{};
            auto changes = m_context->storage().get_all<t_code_action_change>(
                    where(c(&t_code_action_change::code_action_fk) == code_action.id_pk));
            bool in_range = false;
            for (const auto &change: changes) {
                const auto change_start_line = change.start_line.value_or(0);
                const auto change_start_column = change.start_column.value_or(0);
                const auto change_end_line = change.end_line.value_or(change_start_line);
                const auto change_end_column = change.end_column.value_or(change_start_column);
                // CodeAction ranges select the region to inspect. Return actions whose
                // edits overlap that region; requiring an edit to contain the entire
                // selection incorrectly hid all actions for whole-file selections.
                in_range = in_range
                           || (position_less_equal(
                                       change_start_line,
                                       change_start_column,
                                       params.range.end.line,
                                       params.range.end.character)
                               && position_less_equal(
                                       params.range.start.line,
                                       params.range.start.character,
                                       change_end_line,
                                       change_end_column));
                auto change_path = sanitize_to_uri(change.path);
                auto document_uri = static_cast<::lsp::data::document_uri>(change_path.full());
                auto lsp_file_version = open_document_version(document_uri);
                switch (change.operation) {
                    case t_code_action_change::file_change:
                        out_changes.emplace_back(text_document_edit{
                                .textDocument = optional_versioned_text_document_identifier{
                                        .version = lsp_file_version,
                                        .uri = change_path,
                                },
                                .edits = {text_edit{
                                        .range = range{
                                                .start = position{
                                                        .line = change.start_line.value_or(0),
                                                        .character = change.start_column.value_or(0),
                                                },
                                                .end = position{
                                                        .line = change.end_line.value_or(0),
                                                        .character = change.end_column.value_or(0),
                                                },
                                        },
                                        .new_text = change.content.value_or(""s),
                                }},
                        });
                        break;
                    case t_code_action_change::file_create:
                        out_changes.emplace_back(create_file{
                                .uri = change_path,
                                .options = create_file::create_file_options{
                                        .overwrite = false,
                                        .ignore_if_exists = false,
                                },
                        });
                        out_changes.emplace_back(text_document_edit{
                                .textDocument = optional_versioned_text_document_identifier{
                                        .version = lsp_file_version,
                                        .uri = change_path,
                                },
                                .edits = {text_edit{
                                        .range = range{
                                                .start = position{0, 0},
                                                .end = position{0, 0},
                                        },
                                        .new_text = change.content.value_or(""s),
                                }},
                        });
                        break;
                    case t_code_action_change::file_delete:
                        out_changes.emplace_back(lsp::data::delete_file{
                                .uri = change_path,
                                .options = lsp::data::delete_file::delete_file_options{
                                        .recursive = true,
                                        .ignore_if_not_exists = true,
                                },
                        });
                        break;
                    case t_code_action_change::file_rename:
                        out_changes.emplace_back(rename_file{
                                .oldUri = sanitize_to_uri(change.old_path.value_or(""s)),
                                .newUri = change_path,
                                .options = rename_file::rename_file_options{
                                        .overwrite = false,
                                        .ignore_if_exists = false,
                                },
                        });
                        break;
                }
            }
            if (out_changes.empty() || !in_range)
                continue;
            out_data.push_back(lsp::data::code_action{
                    .title = code_action.text,
                    .kind = code_action.kind == database::tables::t_code_action::quick_fix
                            ? code_action_kind::QuickFix
                            : code_action.kind == database::tables::t_code_action::refactor
                              ? code_action_kind::Refactor
                              : code_action.kind == database::tables::t_code_action::extract_refactor
                                ? code_action_kind::RefactorExtract
                                : code_action.kind == database::tables::t_code_action::inline_refactor
                                  ? code_action_kind::RefactorInline
                                  : code_action.kind == database::tables::t_code_action::whole_file
                                    ? code_action_kind::Source
                                    : code_action.kind == database::tables::t_code_action::rewrite_refactor
                                      ? code_action_kind::RefactorRewrite
                                      : code_action_kind::Empty,
                    .isPreferred = true,
                    .edit = workspace_edit{
                            .changes = {},
                            .document_changes = out_changes,
                            .change_annotations = {},
                    },
            });
        }
    }
    return {out_data};
}

std::optional<lsp::data::hover> sqfvm::language_server::language_server::on_textDocument_hover(
        const lsp::data::hover_params &params) {
    if (!m_context)
        return std::nullopt;
    using namespace ::lsp::data;
    using namespace std::string_literals;

    auto path_opt = file_uri_to_path(params.text_document.uri);
    if (!path_opt.has_value())
        return std::nullopt;
    std::lock_guard<std::mutex> analysis_lock(m_analyze_mutex);
    const auto &path = *path_opt;
    auto file_opt = get_file_from_path(path.string(), false);
    if (!file_opt.has_value())
        return std::nullopt;
    auto file = file_opt.value();
    auto hovers = m_context->storage().get_all<database::tables::t_hover>(
            where(c(&database::tables::t_hover::file_fk) == file.id_pk
                  && c(&database::tables::t_hover::start_line) <= params.position.line + 1
                  && c(&database::tables::t_hover::start_column) <= params.position.character + 1
                  && c(&database::tables::t_hover::end_line) >= params.position.line + 1
                  && c(&database::tables::t_hover::end_column) >= params.position.character + 1));
    if (hovers.empty())
        return std::nullopt;

    std::vector<hover> out_hovers;
    for (const auto &hover: hovers) {
        out_hovers.emplace_back(
                markup_content{markup_kind::Markdown, hover.markdown},
                range{
                        .start = position{
                                .line = hover.start_line,
                                .character = hover.start_column,
                        },
                        .end = position{
                                .line = hover.end_line,
                                .character = hover.end_column,
                        },
                });
    }

    if (out_hovers.size() == 1)
        return out_hovers.front();

    std::stringstream sstream;
    position smallest_start = out_hovers.front().range->start;
    position largest_end = out_hovers.front().range->end;

    for (const auto &hover: out_hovers) {
        if (hover.range->start.line < smallest_start.line ||
            (hover.range->start.line == smallest_start.line && hover.range->start.character < smallest_start.character))
            smallest_start = hover.range->start;
        if (hover.range->end.line > largest_end.line ||
            (hover.range->end.line == largest_end.line && hover.range->end.character > largest_end.character))
            largest_end = hover.range->end;
        if (sstream.tellp() > 0)
            sstream << "\n\n";
        sstream << hover.contents.value;
    }

    return hover{
            .contents = markup_content{markup_kind::Markdown, sstream.str()},
            .range = range{
                    .start = smallest_start,
                    .end = largest_end,
            },
    };
}
