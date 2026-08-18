#pragma once

#include "dap_transport.hpp"

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace sqf::runtime {
    class runtime;
    class frame;
}

namespace sqfvm::dap {
    class adapter_logger;

    class debug_adapter {
        static constexpr int main_thread_id = 1;

        transport m_transport;
        std::unique_ptr<adapter_logger> m_logger;
        std::unique_ptr<::sqf::runtime::runtime> m_runtime;
        std::thread m_execution_thread;
        std::atomic_bool m_execution_running{false};
        std::atomic_bool m_pause_requested{false};
        std::atomic_bool m_last_stop_was_breakpoint{false};
        std::atomic_bool m_should_exit{false};
        std::atomic_bool m_terminated_sent{false};
        std::mutex m_session_mutex;

        bool m_client_lines_start_at_one = true;
        bool m_client_columns_start_at_one = true;
        bool m_initialized = false;
        bool m_launch_pending = false;
        bool m_configuration_done = false;
        bool m_stop_on_entry = true;
        bool m_no_debug = false;
        std::atomic_bool m_stopped{false};
        std::int64_t m_pending_launch_sequence = 0;
        std::filesystem::path m_program;
        int m_next_breakpoint_id = 1;
        int m_next_variables_reference = 1;

        struct breakpoint_record {
            int id;
            std::string file;
            std::size_t runtime_line;
            bool verified;
        };
        std::mutex m_breakpoints_mutex;
        std::unordered_map<std::string, std::vector<breakpoint_record>> m_breakpoints;
        std::unordered_map<std::string, std::vector<breakpoint_record>> m_active_breakpoints;
        std::unordered_map<int, std::vector<nlohmann::json>> m_variables;

        void dispatch(const nlohmann::json &request);
        void respond(const nlohmann::json &request, nlohmann::json body = nlohmann::json::object());
        void fail(const nlohmann::json &request, const std::string &message);
        void event(const std::string &name, nlohmann::json body = nlohmann::json::object());
        void output(const std::string &text, const std::string &category);

        void on_initialize(const nlohmann::json &request);
        void on_launch(const nlohmann::json &request);
        void on_set_breakpoints(const nlohmann::json &request);
        void on_configuration_done(const nlohmann::json &request);
        void on_threads(const nlohmann::json &request);
        void on_stack_trace(const nlohmann::json &request);
        void on_scopes(const nlohmann::json &request);
        void on_variables(const nlohmann::json &request);
        void on_execution(const nlohmann::json &request);
        void on_pause(const nlohmann::json &request);
        void on_disconnect(const nlohmann::json &request, bool terminate_request);

        bool prepare_runtime(const nlohmann::json &arguments, std::string &error);
        void apply_breakpoints();
        void complete_launch();
        void start_execution(const std::string &command);
        void execution_worker(std::string command);
        void join_finished_execution();
        void stop_runtime();
        void emit_terminated(int exit_code = 0);
        void invalidate_handles();
        ::sqf::runtime::frame *find_frame(int frame_id);
        int create_variable_set(::sqf::runtime::frame &frame, bool globals);
        int client_line(std::size_t runtime_line) const;
        int client_column(std::size_t runtime_column) const;

    public:
        debug_adapter(std::istream &input, std::ostream &output);
        ~debug_adapter();

        debug_adapter(const debug_adapter &) = delete;
        debug_adapter &operator=(const debug_adapter &) = delete;

        int run();
    };
}
