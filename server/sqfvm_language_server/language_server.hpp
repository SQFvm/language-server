#ifndef SQFVM_LANGUAGE_SERVER_LANGUAGE_SERVER_HPP
#define SQFVM_LANGUAGE_SERVER_LANGUAGE_SERVER_HPP

#include "sqfvm_factory.hpp"
#include "lsp/server.hpp"
#include "git_sha1.h"
#include "analysis/analyzer.hpp"
#include "analysis_scheduler.hpp"
#include "runtime/runtime.h"
#include "database/context.hpp"
#include <filesystem>
#include <vector>
#include <memory>
#include <sstream>
#include <functional>
#include <atomic>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace sqfvm::language_server {
    class language_server : public ::lsp::server {
        ::lsp::data::initialize_params m_client_params;
        std::filesystem::path m_lsp_folder;
        std::filesystem::path m_db_path;
        analysis::analyzer_factory m_analyzer_factory;
        std::shared_ptr<database::context> m_context;
        std::unordered_map<::lsp::data::document_uri, ::lsp::data::integer> m_versions;
        struct document_overlay {
            std::filesystem::path path;
            std::string text;
            std::optional<::lsp::data::integer> version;
            analysis_scheduler::generation_t generation{};
            analysis_scheduler::generation_t applied_generation{};
            bool is_open{true};
        };
        std::unordered_map<::lsp::data::document_uri, document_overlay> m_document_overlays;
        mutable std::mutex m_document_mutex;
        sqfvm_factory m_sqfvm_factory;
        std::vector<std::filesystem::path> m_ignored_paths;
        std::vector<std::filesystem::path> m_workspace_paths;
        std::atomic<bool> m_workspace_scan_pending{false};
        std::mutex m_workspace_progress_mutex;
        bool m_workspace_progress_started{false};
        bool m_workspace_progress_finished{false};
        std::mutex m_analyze_mutex;
        analysis_scheduler m_analysis_scheduler;

        database::context::operations::errlogfnc_t context_err_log() {
            return [this](const std::string &message) {
                window_logMessage(
                        ::lsp::data::message_type::Error,
                        message
                );
            };
        }

        void add_ignored_paths(const std::filesystem::path &workspace, const std::filesystem::path &lsp_folder);

        [[nodiscard]] bool is_ignored_path(const std::filesystem::path &path) const;

        [[nodiscard]] bool supports_path(const std::filesystem::path &path) const;

        void register_file_watcher();

        bool delete_file(const std::filesystem::path &file);

        void delete_file(
                database::tables::t_file file,
                std::optional<analysis_scheduler::generation_t> generation = std::nullopt);

        void mark_related_files_as_outdated(const sqfvm::language_server::database::tables::t_file &file);

        bool analyse_file(
                const database::tables::t_file &file,
                std::optional<analysis_scheduler::generation_t> generation = std::nullopt);

        void publish_diagnostics(
                const database::tables::t_file &file,
                bool publish_sub_files = true,
                std::optional<analysis_scheduler::generation_t> generation = std::nullopt);

        void analyze_outdated_files(
                std::optional<analysis_scheduler::generation_t> generation = std::nullopt);

        void run_scheduled_analysis(analysis_scheduler::generation_t generation) noexcept;

        [[nodiscard]] bool scan_workspace(analysis_scheduler::generation_t generation);

        void request_workspace_progress();

        void finish_workspace_progress(std::string message);

        void schedule_analysis();

        void queue_document_analysis(
                const ::lsp::data::document_uri &uri,
                const std::filesystem::path &path,
                std::string text,
                std::optional<::lsp::data::integer> version,
                bool is_open);

        [[nodiscard]] std::optional<std::string> open_document_text(const std::filesystem::path &path) const;

        [[nodiscard]] std::optional<::lsp::data::integer>
        open_document_version(const ::lsp::data::document_uri &uri) const;

        [[nodiscard]] bool analysis_is_current(
                const std::optional<analysis_scheduler::generation_t> &generation) const;

        void push_file_history(
                const ::sqfvm::language_server::database::tables::t_file &file,
                std::string contents,
                bool is_external = false);

        void set_analysis_overlay_marker(
                const ::sqfvm::language_server::database::tables::t_file &file,
                bool used_overlay);

        void debug_print_sqfvm_vpath_start_parameters();

        bool index_created_path(const std::filesystem::path &path);

        bool index_changed_path(const std::filesystem::path &path);

        bool index_deleted_path(const std::filesystem::path &path);

        [[nodiscard]] std::string add_or_update_pboprefix_mapping_safe(const std::filesystem::path &);

        void mark_all_files_as_outdated();
        void add_or_update_pboprefix_mapping_logging(const std::filesystem::path &);
        void remove_pboprefix_mapping(const std::filesystem::path &);

        std::optional<database::tables::t_file> get_file_from_path(
                const std::filesystem::path &path,
                bool create_if_not_exists = false);

    protected:
        ::lsp::data::initialize_result on_initialize(const ::lsp::data::initialize_params &params) override;

        void on_shutdown() override;

        void after_initialize(const ::lsp::data::initialize_params &params) override;

        void on_initialized() override;

        void on_workspace_didChangeConfiguration(const ::lsp::data::did_change_configuration_params &params) override;

        void on_workspace_didChangeWatchedFiles(
                const ::lsp::data::did_change_watched_files_params &params) override;

        void on_textDocument_didOpen(const ::lsp::data::did_open_text_document_params &params) override;

        void on_textDocument_didChange(const ::lsp::data::did_change_text_document_params &params) override;

        void on_textDocument_didSave(const ::lsp::data::did_save_text_document_params &params) override;

        void on_textDocument_didClose(const ::lsp::data::did_close_text_document_params &params) override;

        std::optional<std::vector<lsp::data::location>>
        on_textDocument_references(const lsp::data::references_params &params) override;

        std::optional<std::vector<lsp::data::location>>
        on_textDocument_definition(const lsp::data::definition_params &params) override;


        std::optional<std::vector<::lsp::data::folding_range>>
        on_textDocument_foldingRange(const ::lsp::data::folding_range_params &params) override;

        std::optional<::lsp::data::completion_list>
        on_textDocument_completion(const ::lsp::data::completion_params &params) override;

        std::optional<std::vector<std::variant<lsp::data::command, lsp::data::code_action>>>
        on_textDocument_codeAction(const lsp::data::code_action_params &params) override;

        std::optional<std::vector<lsp::data::inlay_hint>>
        on_textDocument_inlayHint(const lsp::data::inlay_hint_params &params) override;

        std::optional<lsp::data::hover> on_textDocument_hover(const lsp::data::hover_params &params) override;

    public:
        language_server();
        language_server(jsonrpc&& rpc);
        ~language_server();

        void ensure_git_ignore_file_exists();

        void log_sqlite_migration_report();

        void mark_file_as_outdated(const std::filesystem::path &path);

        void window_log(
                ::lsp::data::message_type type,
                const std::function<void(std::stringstream &sstream)> &func) {
            std::stringstream sstream;
            func(sstream);
            window_logMessage(type, sstream.str());
        }
    };
}
#endif // SQFVM_LANGUAGE_SERVER_LANGUAGE_SERVER_HPP
