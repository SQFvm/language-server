#include "../debug_adapter.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <thread>

namespace {
    using json = nlohmann::json;
    using clock = std::chrono::steady_clock;

    class blocking_input_buffer final : public std::streambuf {
        std::mutex m_mutex;
        std::condition_variable m_ready;
        std::deque<char> m_bytes;
        bool m_closed = false;
        char m_current{};

    protected:
        int_type underflow() override {
            std::unique_lock lock(m_mutex);
            m_ready.wait(lock, [&] { return m_closed || !m_bytes.empty(); });
            if (m_bytes.empty())
                return traits_type::eof();
            m_current = m_bytes.front();
            m_bytes.pop_front();
            setg(&m_current, &m_current, &m_current + 1);
            return traits_type::to_int_type(m_current);
        }

    public:
        void append(const std::string &bytes) {
            {
                std::lock_guard lock(m_mutex);
                m_bytes.insert(m_bytes.end(), bytes.begin(), bytes.end());
            }
            m_ready.notify_all();
        }

        void close() {
            {
                std::lock_guard lock(m_mutex);
                m_closed = true;
            }
            m_ready.notify_all();
        }
    };

    class blocking_output_buffer final : public std::streambuf {
        std::mutex m_mutex;
        std::condition_variable m_ready;
        std::deque<char> m_bytes;

    protected:
        std::streamsize xsputn(const char *data, std::streamsize count) override {
            {
                std::lock_guard lock(m_mutex);
                m_bytes.insert(m_bytes.end(), data, data + count);
            }
            m_ready.notify_all();
            return count;
        }

        int_type overflow(int_type value) override {
            if (traits_type::eq_int_type(value, traits_type::eof()))
                return traits_type::not_eof(value);
            {
                std::lock_guard lock(m_mutex);
                m_bytes.push_back(traits_type::to_char_type(value));
            }
            m_ready.notify_all();
            return value;
        }

    public:
        bool take(char &value, clock::time_point deadline) {
            std::unique_lock lock(m_mutex);
            if (!m_ready.wait_until(lock, deadline, [&] { return !m_bytes.empty(); }))
                return false;
            value = m_bytes.front();
            m_bytes.pop_front();
            return true;
        }
    };

    class dap_session {
        blocking_input_buffer m_input_buffer;
        blocking_output_buffer m_output_buffer;
        std::istream m_input{&m_input_buffer};
        std::ostream m_output{&m_output_buffer};
        sqfvm::dap::debug_adapter m_adapter{m_input, m_output};
        std::thread m_worker{[this] { m_adapter.run(); }};
        int m_next_sequence = 1;

        std::string read_line(clock::time_point deadline) {
            std::string line;
            char value{};
            while (m_output_buffer.take(value, deadline)) {
                if (value == '\n') {
                    if (!line.empty() && line.back() == '\r')
                        line.pop_back();
                    return line;
                }
                line.push_back(value);
            }
            throw std::runtime_error("timed out reading DAP header");
        }

    public:
        ~dap_session() {
            m_input_buffer.close();
            if (m_worker.joinable())
                m_worker.join();
        }

        int request(std::string command, json arguments = json::object()) {
            const auto sequence = m_next_sequence++;
            json message = {
                    {"seq", sequence},
                    {"type", "request"},
                    {"command", std::move(command)},
                    {"arguments", std::move(arguments)},
            };
            const auto body = message.dump();
            m_input_buffer.append(
                    "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
            return sequence;
        }

        json next_message(std::chrono::seconds timeout = std::chrono::seconds(8)) {
            const auto deadline = clock::now() + timeout;
            std::optional<std::size_t> length;
            while (true) {
                const auto line = read_line(deadline);
                if (line.empty())
                    break;
                const auto separator = line.find(':');
                if (separator != std::string::npos && line.substr(0, separator) == "Content-Length")
                    length = static_cast<std::size_t>(std::stoull(line.substr(separator + 1)));
            }
            if (!length.has_value())
                throw std::runtime_error("DAP output omitted Content-Length");
            std::string body(*length, '\0');
            for (auto &value: body) {
                if (!m_output_buffer.take(value, deadline))
                    throw std::runtime_error("timed out reading DAP body");
            }
            return json::parse(body);
        }

        json wait_for(const std::function<bool(const json &)> &predicate) {
            for (std::size_t count = 0; count < 1000; ++count) {
                auto message = next_message();
                if (predicate(message))
                    return message;
            }
            throw std::runtime_error("too many unrelated DAP messages");
        }

        json wait_for_response(int request_sequence) {
            auto response = wait_for([&](const json &message) {
                return message.value("type", "") == "response"
                       && message.value("request_seq", 0) == request_sequence;
            });
            if (!response.value("success", false))
                throw std::runtime_error("DAP request failed: " + response.value("message", "unknown error"));
            return response;
        }

        json wait_for_event(const std::string &name) {
            return wait_for([&](const json &message) {
                return message.value("type", "") == "event" && message.value("event", "") == name;
            });
        }

        void initialize() {
            wait_for_response(request("initialize", {
                    {"adapterID", "sqfvm-test"},
                    {"linesStartAt1", true},
                    {"columnsStartAt1", true},
            }));
        }

        void disconnect() {
            wait_for_response(request("disconnect", {{"terminateDebuggee", true}}));
            m_input_buffer.close();
            if (m_worker.joinable())
                m_worker.join();
        }
    };

    class temporary_project {
        std::filesystem::path m_root;

    public:
        temporary_project() {
            const auto suffix = std::to_string(clock::now().time_since_epoch().count());
            m_root = std::filesystem::temp_directory_path() / ("sqfvm-dap-tests-" + suffix);
            std::filesystem::create_directories(m_root);
        }

        ~temporary_project() {
            std::error_code ignored;
            std::filesystem::remove_all(m_root, ignored);
        }

        const std::filesystem::path &root() const { return m_root; }

        std::filesystem::path write(const std::filesystem::path &relative, const std::string &contents) {
            const auto path = m_root / relative;
            std::filesystem::create_directories(path.parent_path());
            std::ofstream stream(path, std::ios::binary);
            stream << contents;
            stream.close();
            if (!stream)
                throw std::runtime_error("failed to write DAP test fixture");
            return path;
        }
    };

    void configure_direct_launch(
            dap_session &session,
            const std::filesystem::path &program,
            bool stop_on_entry,
            bool no_debug) {
        session.initialize();
        session.request("launch", {
                {"program", program.string()},
                {"cwd", program.parent_path().string()},
                {"stopOnEntry", stop_on_entry},
                {"noDebug", no_debug},
        });
        session.wait_for_event("initialized");
        const auto breakpoints = session.request("setBreakpoints", {
                {"source", {{"name", program.filename().string()}, {"path", program.string()}}},
                {"breakpoints", json::array({{{"line", 2}}})},
        });
        const auto response = session.wait_for_response(breakpoints);
        if (!response["body"]["breakpoints"][0].value("verified", false))
            throw std::runtime_error("test breakpoint was not verified");
        session.wait_for_response(session.request("configurationDone"));
    }

    void breakpoint_resume_and_entry_semantics(const std::filesystem::path &program) {
        dap_session session;
        configure_direct_launch(session, program, true, false);

        const auto entry = session.wait_for_event("stopped");
        if (entry["body"].value("reason", "") != "entry")
            throw std::runtime_error("stopOnEntry did not produce an entry stop");

        session.wait_for_response(session.request("continue", {{"threadId", 1}}));
        const auto breakpoint = session.wait_for_event("stopped");
        if (breakpoint["body"].value("reason", "") != "breakpoint")
            throw std::runtime_error("breakpoint was skipped after stopOnEntry");
        const auto first_stack = session.wait_for_response(
                session.request("stackTrace", {{"threadId", 1}}));
        if (first_stack["body"]["stackFrames"][0].value("line", 0) != 2)
            throw std::runtime_error("breakpoint reported the rewound frame line");

        session.wait_for_response(session.request("continue", {{"threadId", 1}}));
        session.wait_for_event("terminated");
        session.disconnect();
    }

    void no_debug_ignores_breakpoints(const std::filesystem::path &program) {
        dap_session session;
        // Run Without Debugging must override a launch.json stopOnEntry setting.
        configure_direct_launch(session, program, true, true);
        while (true) {
            const auto message = session.next_message();
            if (message.value("type", "") == "event" && message.value("event", "") == "stopped")
                throw std::runtime_error("noDebug launch stopped at a breakpoint");
            if (message.value("type", "") == "event" && message.value("event", "") == "terminated")
                break;
        }
        session.disconnect();
    }

    void launch_running_program(dap_session &session, const std::filesystem::path &program) {
        session.initialize();
        session.request("launch", {
                {"program", program.string()},
                {"cwd", program.parent_path().string()},
                {"stopOnEntry", false},
                {"noDebug", false},
        });
        session.wait_for_event("initialized");
    }

    void immediate_pause_and_running_breakpoint_update(const std::filesystem::path &program) {
        dap_session session;
        launch_running_program(session, program);
        const auto configured = session.request("configurationDone");
        const auto set_breakpoints = session.request("setBreakpoints", {
                {"source", {{"name", program.filename().string()}, {"path", program.string()}}},
                {"breakpoints", json::array({{{"line", 1}}})},
        });
        const auto pause = session.request("pause", {{"threadId", 1}});
        session.wait_for_response(configured);
        const auto staged = session.wait_for_response(set_breakpoints);
        if (staged["body"]["breakpoints"][0].value("message", "").find("staged") == std::string::npos)
            throw std::runtime_error("running breakpoint update was not explicitly staged");
        session.wait_for_response(pause);
        const auto stopped = session.wait_for_event("stopped");
        if (stopped["body"].value("reason", "") != "pause")
            throw std::runtime_error("immediate pause was lost during worker startup");

        session.wait_for_response(session.request("continue", {{"threadId", 1}}));
        const auto breakpoint = session.wait_for_event("stopped");
        if (breakpoint["body"].value("reason", "") != "breakpoint")
            throw std::runtime_error("staged breakpoint was not activated at the pause");
        session.disconnect();
    }

    void immediate_disconnect_does_not_hang(const std::filesystem::path &program) {
        dap_session session;
        launch_running_program(session, program);
        session.request("configurationDone");
        session.disconnect();
    }

    void direct_sqf_relative_include_is_resolved(temporary_project &project) {
        project.write("includes/direct_fragment.sqf", "private _included = 1;");
        const auto program = project.write(
                "include_main.sqf", "#include \"includes/direct_fragment.sqf\"\nprivate _main = 2;");
        dap_session session;
        session.initialize();
        session.request("launch", {
                {"program", program.string()},
                {"cwd", project.root().string()},
                {"stopOnEntry", false},
                {"noDebug", true},
        });
        session.wait_for_event("initialized");
        session.wait_for_response(session.request("configurationDone"));
        while (true) {
            const auto message = session.next_message();
            if (message.value("type", "") == "event" && message.value("event", "") == "stopped")
                throw std::runtime_error("direct SQF include launch stopped instead of completing");
            if (message.value("type", "") == "event" && message.value("event", "") == "terminated")
                break;
        }
        session.disconnect();
    }

    void cfg_functions_launch_preloads_code(temporary_project &project) {
        const auto config = project.write("description.ext", "#include \"cfg_functions.inc\"\n");
        project.write("cfg_functions.inc", R"(
class CfgFunctions {
    class TAG {
        class Category {
            class helper {};
            class main {};
        };
    };
};
)");
        project.write("Functions/Category/fn_helper.sqf", "private _answer = 42;\n_answer");
        project.write("Functions/Category/fn_main.sqf", "[] call TAG_fnc_helper;");

        dap_session session;
        session.initialize();
        session.request("launch", {
                {"config", config.string()},
                {"function", "tag_FNC_MAIN"},
                {"cwd", project.root().string()},
                {"stopOnEntry", false},
                {"noDebug", true},
        });
        session.wait_for_event("initialized");
        session.wait_for_response(session.request("configurationDone"));
        while (true) {
            const auto message = session.next_message();
            if (message.value("type", "") == "event" && message.value("event", "") == "stopped")
                throw std::runtime_error("CfgFunctions launch stopped instead of completing: "
                                         + message.dump());
            if (message.value("type", "") == "event" && message.value("event", "") == "terminated")
                break;
        }
        session.disconnect();
    }

    void cfg_functions_declared_bootstrap_uses_pbo_mapping_and_lifecycle_order(
            temporary_project &project) {
        const auto addon_root = std::filesystem::path("addons/lifecycle");
        project.write(addon_root / "$PBOPREFIX$.txt", "x\\test\\lifecycle\r\n");
        const auto config = project.write(addon_root / "config.cpp", R"(
class CfgPatches {
    class Test_Lifecycle {
        requiredAddons[] = {"A3_Data_F"};
    };
};
class CfgFunctions {
    class TAG {
        class Lifecycle {
            file = "x/test/lifecycle/functions";
            class beforeConfig { preStart = 1; };
            class beforeMission { preInit = 1; };
            class afterMission { postInit = 1; };
            class main {};
        };
    };
};
)");
        project.write(addon_root / "functions/fn_beforeConfig.sqf", R"(
if ((_this select 0) != "preStart") then { exitcode__ 20; };
bootstrapValue = 1;
)");
        project.write(addon_root / "functions/fn_beforeMission.sqf", R"(
if ((_this select 0) != "preInit") then { exitcode__ 21; };
bootstrapValue = bootstrapValue * 10 + 2;
)");
        project.write(addon_root / "functions/fn_afterMission.sqf", R"(
if ((_this select 0) != "postInit") then { exitcode__ 22; };
if (_this select 1) then { exitcode__ 23; };
bootstrapValue = bootstrapValue * 10 + 3;
)");
        project.write(addon_root / "functions/fn_main.sqf", R"(
if (bootstrapValue != 123) then { exitcode__ 24; };
)");

        dap_session session;
        session.initialize();
        session.request("launch", {
                {"config", config.string()},
                {"function", "TAG_fnc_main"},
                {"cwd", project.root().string()},
                {"cfgFunctionsBootstrap", "declared"},
                {"availableAddons", json::array({"A3_Data_F"})},
                {"didJIP", false},
                {"stopOnEntry", false},
                {"noDebug", true},
        });
        session.wait_for_event("initialized");
        session.wait_for_response(session.request("configurationDone"));

        std::optional<int> exit_code;
        while (true) {
            const auto message = session.next_message();
            if (message.value("type", "") == "event" && message.value("event", "") == "stopped")
                throw std::runtime_error("declared CfgFunctions bootstrap stopped: " + message.dump());
            if (message.value("type", "") == "event" && message.value("event", "") == "exited")
                exit_code = message["body"].value("exitCode", -1);
            if (message.value("type", "") == "event" && message.value("event", "") == "terminated")
                break;
        }
        if (exit_code != std::optional<int>{0})
            throw std::runtime_error("declared CfgFunctions bootstrap failed with exit code "
                                     + (exit_code.has_value() ? std::to_string(*exit_code) : "<missing>"));
        session.disconnect();
    }

    void cfg_functions_dependency_filter_rejects_an_unavailable_selected_entry(
            temporary_project &project) {
        const auto addon_root = std::filesystem::path("addons/dependencies");
        project.write(addon_root / "$PBOPREFIX$", "x/test/dependencies");
        const auto config = project.write(addon_root / "config.cpp", R"(
class CfgPatches {
    class Test_Dependencies {
        requiredAddons[] = {"A3_Data_F"};
    };
};
class CfgFunctions {
    class TAG {
        class DependencyBound {
            file = "x/test/dependencies/functions";
            requiredAddons[] = {"CBA_Main"};
            class main {};
        };
    };
};
)");
        project.write(addon_root / "functions/fn_main.sqf", "private _loaded = true;");

        dap_session session;
        session.initialize();
        const auto launch = session.request("launch", {
                {"config", config.string()},
                {"function", "TAG_fnc_main"},
                {"cwd", project.root().string()},
                {"availableAddons", json::array()},
                {"stopOnEntry", false},
                {"noDebug", true},
        });
        const auto response = session.wait_for([&](const json &message) {
            return message.value("type", "") == "response"
                   && message.value("request_seq", 0) == launch;
        });
        if (response.value("success", true))
            throw std::runtime_error("launch accepted a selected function with an unavailable dependency");
        if (response.value("message", "").find("CBA_Main") == std::string::npos)
            throw std::runtime_error("dependency failure did not identify the unavailable addon: "
                                     + response.dump());
        session.wait_for_event("terminated");
        session.disconnect();
    }
}

int main() {
    try {
        temporary_project project;
        const auto program = project.write(
                "direct.sqf", "private _value = 0;\n_value = 1;\n_value = 2;");
        const auto infinite_program = project.write(
                "infinite.sqf", "while { true } do { private _value = 1; };");
        const auto run = [](const char *name, const auto &test) {
            try {
                test();
            } catch (const std::exception &error) {
                throw std::runtime_error(std::string(name) + ": " + error.what());
            }
        };
        run("breakpoint resume", [&] { breakpoint_resume_and_entry_semantics(program); });
        run("noDebug", [&] { no_debug_ignores_breakpoints(program); });
        run("immediate pause", [&] { immediate_pause_and_running_breakpoint_update(infinite_program); });
        run("immediate disconnect", [&] { immediate_disconnect_does_not_hang(infinite_program); });
        run("direct include", [&] { direct_sqf_relative_include_is_resolved(project); });
        run("CfgFunctions launch", [&] { cfg_functions_launch_preloads_code(project); });
        run("CfgFunctions declared bootstrap", [&] {
            cfg_functions_declared_bootstrap_uses_pbo_mapping_and_lifecycle_order(project);
        });
        run("CfgFunctions dependency filtering", [&] {
            cfg_functions_dependency_filter_rejects_an_unavailable_selected_entry(project);
        });
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "DAP integration regression failed: " << error.what() << '\n';
        return 1;
    }
}
