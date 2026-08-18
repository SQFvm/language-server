#include "debug_adapter.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <functional>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <utility>

#include <fileio/default.h>
#include <operators/ops.h>
#include <parser/config/config_parser.hpp>
#include <parser/preprocessor/default.h>
#include <parser/sqf/sqf_parser.hpp>
#include <runtime/d_code.h>
#include <runtime/diagnostics/breakpoint.h>
#include <runtime/frame.h>
#include <runtime/runtime.h>

#include <sqfvm_language_server/arma/cfg_functions.hpp>

namespace {
    std::string normalized_path(const std::filesystem::path &input) {
        std::error_code error;
        auto path = std::filesystem::weakly_canonical(input, error);
        if (error)
            path = std::filesystem::absolute(input, error).lexically_normal();
        return path.string();
    }

    std::string path_key(const std::filesystem::path &input) {
        auto value = normalized_path(input);
#ifdef _WIN32
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char character) {
            return static_cast<char>(std::tolower(character));
        });
#endif
        return value;
    }

    bool ascii_iequals(std::string_view left, std::string_view right) {
        return left.size() == right.size()
               && std::equal(left.begin(), left.end(), right.begin(), [](unsigned char lhs, unsigned char rhs) {
                   return std::tolower(lhs) == std::tolower(rhs);
               });
    }
}

namespace sqfvm::dap {
    class adapter_logger final : public Logger {
        std::function<void(const std::string &, const std::string &)> m_callback;

    public:
        explicit adapter_logger(std::function<void(const std::string &, const std::string &)> callback)
                : m_callback(std::move(callback)) {}

        void log(const LogMessageBase &message) override {
            const auto category = message.getLevel() <= loglevel::error ? "stderr" : "stdout";
            m_callback(message.formatMessage(), category);
        }
    };

    debug_adapter::debug_adapter(std::istream &input, std::ostream &output_stream)
            : m_transport(input, output_stream),
              m_logger(std::make_unique<adapter_logger>([this](const auto &text, const auto &category) {
                  output(text, category);
              })) {}

    debug_adapter::~debug_adapter() {
        stop_runtime();
    }

    int debug_adapter::run() {
        while (!m_should_exit.load(std::memory_order_acquire)) {
            auto message = m_transport.read();
            if (!message.has_value())
                break;
            try {
                dispatch(*message);
            } catch (const std::exception &error) {
                if (message->value("type", "") == "request")
                    fail(*message, error.what());
            }
        }
        stop_runtime();
        return 0;
    }

    void debug_adapter::dispatch(const nlohmann::json &request) {
        if (request.value("type", "") != "request")
            return;
        const auto command = request.value("command", "");
        if (command == "initialize")
            on_initialize(request);
        else if (command == "launch")
            on_launch(request);
        else if (command == "setBreakpoints")
            on_set_breakpoints(request);
        else if (command == "configurationDone")
            on_configuration_done(request);
        else if (command == "threads")
            on_threads(request);
        else if (command == "stackTrace")
            on_stack_trace(request);
        else if (command == "scopes")
            on_scopes(request);
        else if (command == "variables")
            on_variables(request);
        else if (command == "continue" || command == "next" || command == "stepIn" || command == "stepOut")
            on_execution(request);
        else if (command == "pause")
            on_pause(request);
        else if (command == "disconnect")
            on_disconnect(request, false);
        else if (command == "terminate")
            on_disconnect(request, true);
        else
            fail(request, "Unsupported DAP request: " + command);
    }

    void debug_adapter::respond(const nlohmann::json &request, nlohmann::json body) {
        nlohmann::json response = {
                {"type", "response"},
                {"request_seq", request.value("seq", 0)},
                {"success", true},
                {"command", request.value("command", "")},
        };
        if (!body.empty())
            response["body"] = std::move(body);
        m_transport.send(std::move(response));
    }

    void debug_adapter::fail(const nlohmann::json &request, const std::string &message) {
        m_transport.send({
                {"type", "response"},
                {"request_seq", request.value("seq", 0)},
                {"success", false},
                {"command", request.value("command", "")},
                {"message", message},
        });
    }

    void debug_adapter::event(const std::string &name, nlohmann::json body) {
        nlohmann::json message = {{"type", "event"}, {"event", name}};
        if (!body.empty())
            message["body"] = std::move(body);
        m_transport.send(std::move(message));
    }

    void debug_adapter::output(const std::string &text, const std::string &category) {
        event("output", {{"category", category}, {"output", text + "\n"}});
    }

    void debug_adapter::on_initialize(const nlohmann::json &request) {
        const auto arguments = request.value("arguments", nlohmann::json::object());
        m_client_lines_start_at_one = arguments.value("linesStartAt1", true);
        m_client_columns_start_at_one = arguments.value("columnsStartAt1", true);
        m_initialized = true;
        respond(request, {
                {"supportsConfigurationDoneRequest", true},
                {"supportsTerminateRequest", true},
        });
    }

    void debug_adapter::on_launch(const nlohmann::json &request) {
        if (!m_initialized) {
            fail(request, "The debug adapter must be initialized before launch.");
            return;
        }
        if (m_launch_pending || m_runtime) {
            fail(request, "A debug session is already active.");
            return;
        }

        const auto arguments = request.value("arguments", nlohmann::json::object());
        // These flags affect runtime construction (notably whether pre-existing
        // breakpoint requests are installed), so assign them before preparation.
        m_stop_on_entry = arguments.value("stopOnEntry", true);
        m_no_debug = arguments.value("noDebug", false);
        std::string error;
        if (!prepare_runtime(arguments, error)) {
            fail(request, error);
            emit_terminated(1);
            return;
        }

        m_pending_launch_sequence = request.value("seq", 0);
        m_launch_pending = true;
        m_configuration_done = false;
        event("initialized");
    }

    bool debug_adapter::prepare_runtime(const nlohmann::json &arguments, std::string &error) {
        const auto has_string = [&](const char *name) {
            return arguments.contains(name) && arguments[name].is_string()
                   && !arguments[name].get_ref<const std::string &>().empty();
        };
        const bool has_program = has_string("program");
        const bool has_config = has_string("config");
        const bool has_function = has_string("function");
        if (has_program && (has_config || has_function)) {
            error = "launch accepts either 'program' or 'config' plus 'function', not both.";
            return false;
        }
        if (!has_program && (!has_config || !has_function)) {
            error = "launch requires either an SQF file in 'program', or both 'config' and 'function'.";
            return false;
        }

        std::filesystem::path base = std::filesystem::current_path();
        if (arguments.contains("cwd") && arguments["cwd"].is_string())
            base = arguments["cwd"].get<std::string>();
        base = normalized_path(base);

        ::sqf::runtime::runtime::runtime_conf configuration;
        configuration.disable_networking = true;
        configuration.max_loop_iterations_in_unscheduled = std::numeric_limits<std::size_t>::max();
        m_runtime = std::make_unique<::sqf::runtime::runtime>(*m_logger, configuration);
        m_runtime->fileio(std::make_unique<::sqf::fileio::impl_default>(*m_logger));
        m_runtime->parser_config(std::make_unique<::sqf::parser::config::parser>(*m_logger));
        m_runtime->parser_sqf(std::make_unique<::sqf::parser::sqf::parser>(*m_logger));
        m_runtime->parser_preprocessor(std::make_unique<::sqf::parser::preprocessor::impl_default>(*m_logger));
        ::sqf::operators::ops(*m_runtime);

        // A normal project root mapping is required for relative #include paths;
        // add_mapping_auto only discovers nested $PBOPREFIX$ roots.
        m_runtime->fileio().add_mapping(base.string(), "");
        m_runtime->fileio().add_mapping_auto(base.string());
        if (arguments.contains("pathMappings") && arguments["pathMappings"].is_array()) {
            for (const auto &mapping: arguments["pathMappings"]) {
                if (mapping.is_object() && mapping.contains("physical") && mapping.contains("virtual")
                    && mapping["physical"].is_string() && mapping["virtual"].is_string()) {
                    m_runtime->fileio().add_mapping(
                            mapping["physical"].get<std::string>(), mapping["virtual"].get<std::string>());
                }
            }
        }

        auto fail_preparation = [&](std::string message) {
            error = std::move(message);
            m_runtime.reset();
            return false;
        };
        auto parse_script = [&](const ::sqf::runtime::fileio::pathinfo &path,
                                ::sqf::runtime::instruction_set &instructions,
                                std::string &parse_error) {
            const auto contents = m_runtime->fileio().read_file(path);
            auto preprocessed = m_runtime->parser_preprocessor().preprocess(*m_runtime, contents, path);
            if (!preprocessed.has_value()) {
                parse_error = "Preprocessing failed for: " + path.physical;
                return false;
            }
            auto parsed = m_runtime->parser_sqf().parse(*m_runtime, *preprocessed, path);
            if (!parsed.has_value()) {
                parse_error = "Parsing failed for: " + path.physical;
                return false;
            }
            instructions = std::move(*parsed);
            return true;
        };

        ::sqf::runtime::instruction_set entry_instructions;
        std::string context_name;
        if (has_program) {
            auto requested_program = std::filesystem::path(arguments["program"].get<std::string>());
            if (requested_program.is_relative())
                requested_program = base / requested_program;
            m_program = normalized_path(requested_program);
            if (!std::filesystem::is_regular_file(m_program))
                return fail_preparation("SQF program does not exist: " + m_program.string());

            const ::sqf::runtime::fileio::pathinfo info{m_program.string(), {}};
            std::string parse_error;
            if (!parse_script(info, entry_instructions, parse_error))
                return fail_preparation(std::move(parse_error));
            context_name = m_program.filename().string();
        } else {
            namespace arma = sqfvm::language_server::arma;
            auto config_path = std::filesystem::path(arguments["config"].get<std::string>());
            if (config_path.is_relative())
                config_path = base / config_path;
            config_path = normalized_path(config_path);
            if (!std::filesystem::is_regular_file(config_path))
                return fail_preparation("Arma config does not exist: " + config_path.string());

            const auto config_contents = ::sqf::runtime::fileio::read_file_from_disk(config_path.string());
            if (!config_contents.has_value())
                return fail_preparation("Failed to read Arma config: " + config_path.string());
            const ::sqf::runtime::fileio::pathinfo config_info{config_path.string(), {}};
            auto preprocessed_config = m_runtime->parser_preprocessor().preprocess(
                    *m_runtime, *config_contents, config_info);
            if (!preprocessed_config.has_value())
                return fail_preparation("Preprocessing failed for Arma config: " + config_path.string());
            auto catalog = arma::parse_cfg_functions(
                    *m_logger, std::move(*preprocessed_config), config_path,
                    arma::config_source_kind_from_path(config_path));
            if (!catalog.has_value())
                return fail_preparation("Parsing CfgFunctions failed for: " + config_path.string());

            const auto requested_function = arguments["function"].get<std::string>();
            const auto selected = std::find_if(
                    catalog->functions.begin(), catalog->functions.end(), [&](const auto &function) {
                        return ascii_iequals(function.qualified_name, requested_function);
                    });
            if (selected == catalog->functions.end())
                return fail_preparation("CfgFunctions does not declare '" + requested_function + "'.");
            if (!ascii_iequals(selected->extension, ".sqf")) {
                return fail_preparation(
                        "The selected CfgFunctions entry uses '" + selected->extension
                        + "'. The debug adapter currently executes SQF functions only; FSM execution is unsupported.");
            }

            bool selected_loaded = false;
            auto mission_namespace = m_runtime->default_value_scope();
            for (const auto &function: catalog->functions) {
                if (!ascii_iequals(function.extension, ".sqf"))
                    continue;

                std::optional<::sqf::runtime::fileio::pathinfo> function_info;
                if (catalog->source_kind == arma::config_source_kind::mission) {
                    if (const auto local = arma::local_mission_script_path(*catalog, function);
                        local.has_value() && std::filesystem::is_regular_file(*local)) {
                        function_info = ::sqf::runtime::fileio::pathinfo{normalized_path(*local), function.script_path};
                    }
                    // A Description.ext may deliberately reference a rooted addon
                    // function. Keep create-file resolution mission-local, but let
                    // explicitly supplied runtime mappings resolve such scripts.
                    if (!function_info.has_value())
                        function_info = m_runtime->fileio().get_info(function.script_path, config_info);
                } else {
                    // Addon paths are deliberately resolved only through SQF-VM's
                    // virtual filesystem and the mappings supplied by the launch.
                    function_info = m_runtime->fileio().get_info(function.script_path, config_info);
                }

                const bool is_selected = ascii_iequals(function.qualified_name, requested_function);
                if (!function_info.has_value()) {
                    if (is_selected) {
                        return fail_preparation(
                                "Unable to resolve CfgFunctions script '" + function.script_path
                                + "'. Add a pathMappings entry for addon paths.");
                    }
                    output("Skipping unresolved CfgFunctions script: " + function.script_path, "stderr");
                    continue;
                }

                ::sqf::runtime::instruction_set instructions;
                std::string parse_error;
                if (!parse_script(*function_info, instructions, parse_error)) {
                    if (is_selected)
                        return fail_preparation(std::move(parse_error));
                    output("Skipping CfgFunctions preload: " + parse_error, "stderr");
                    continue;
                }

                mission_namespace->at(function.qualified_name) =
                        ::sqf::runtime::value(std::make_shared<::sqf::types::d_code>(instructions));
                if (is_selected) {
                    entry_instructions = std::move(instructions);
                    m_program = function_info->physical;
                    context_name = function.qualified_name;
                    selected_loaded = true;
                }
            }
            if (!selected_loaded)
                return fail_preparation("Unable to load CfgFunctions entry '" + requested_function + "'.");
        }

        auto context = m_runtime->context_create().lock();
        context->name(std::move(context_name));
        context->push_frame(::sqf::runtime::frame(m_runtime->default_value_scope(), std::move(entry_instructions)));
        (void) m_runtime->context_active();
        apply_breakpoints();
        invalidate_handles();
        m_stopped.store(true, std::memory_order_release);
        m_last_stop_was_breakpoint.store(false, std::memory_order_release);
        m_terminated_sent.store(false, std::memory_order_release);
        return true;
    }

    void debug_adapter::on_set_breakpoints(const nlohmann::json &request) {
        const auto arguments = request.value("arguments", nlohmann::json::object());
        if (!arguments.contains("source") || !arguments["source"].is_object()
            || !arguments["source"].contains("path") || !arguments["source"]["path"].is_string()) {
            fail(request, "setBreakpoints requires source.path.");
            return;
        }

        const std::filesystem::path source_path(arguments["source"]["path"].get<std::string>());
        const auto physical_path = normalized_path(source_path);
        const auto key = path_key(source_path);
        const bool staged = m_runtime && !m_stopped.load(std::memory_order_acquire);
        std::vector<breakpoint_record> records;
        nlohmann::json response_breakpoints = nlohmann::json::array();
        const auto requested = arguments.value("breakpoints", nlohmann::json::array());
        for (const auto &breakpoint: requested) {
            const auto requested_line = breakpoint.value("line", m_client_lines_start_at_one ? 1 : 0);
            const auto runtime_line = static_cast<std::size_t>(
                    std::max(0, requested_line + (m_client_lines_start_at_one ? 0 : 1)));
            const bool unsupported = breakpoint.contains("condition")
                                     || breakpoint.contains("hitCondition")
                                     || breakpoint.contains("logMessage");
            const bool verified = !unsupported && std::filesystem::is_regular_file(physical_path);
            const auto id = m_next_breakpoint_id++;
            records.push_back({id, physical_path, runtime_line, verified});
            nlohmann::json actual = {
                    {"id", id},
                    {"verified", verified},
                    {"line", client_line(runtime_line)},
                    {"source", {{"name", source_path.filename().string()}, {"path", physical_path}}},
            };
            if (unsupported)
                actual["message"] = "Conditional, hit-count, and log breakpoints are not supported.";
            else if (!verified)
                actual["message"] = "The source file does not exist.";
            else if (staged)
                actual["message"] = "Breakpoint update is staged until SQF-VM next stops.";
            response_breakpoints.push_back(std::move(actual));
        }
        {
            std::lock_guard lock(m_breakpoints_mutex);
            m_breakpoints[key] = std::move(records);
        }
        if (m_runtime && m_stopped.load(std::memory_order_acquire)
            && !m_execution_running.load(std::memory_order_acquire))
            apply_breakpoints();
        respond(request, {{"breakpoints", std::move(response_breakpoints)}});
    }

    void debug_adapter::apply_breakpoints() {
        if (!m_runtime)
            return;
        std::lock_guard lock(m_breakpoints_mutex);
        m_runtime->erase(m_runtime->breakpoints_begin(), m_runtime->breakpoints_end());
        m_active_breakpoints.clear();
        if (m_no_debug)
            return;
        for (const auto &[_, records]: m_breakpoints) {
            for (const auto &record: records) {
                if (record.verified)
                    m_runtime->push_back(::sqf::runtime::diagnostics::breakpoint(record.runtime_line, record.file));
            }
        }
        m_active_breakpoints = m_breakpoints;
    }

    void debug_adapter::on_configuration_done(const nlohmann::json &request) {
        respond(request);
        m_configuration_done = true;
        if (m_launch_pending)
            complete_launch();
    }

    void debug_adapter::complete_launch() {
        respond({{"seq", m_pending_launch_sequence}, {"command", "launch"}});
        m_launch_pending = false;
        if (m_stop_on_entry && !m_no_debug) {
            m_last_stop_was_breakpoint.store(false, std::memory_order_release);
            m_stopped.store(true, std::memory_order_release);
            event("stopped", {
                    {"reason", "entry"},
                    {"threadId", main_thread_id},
                    {"allThreadsStopped", true},
            });
        } else {
            m_stopped.store(false, std::memory_order_release);
            start_execution("continue");
        }
    }

    void debug_adapter::on_threads(const nlohmann::json &request) {
        if (!m_runtime) {
            respond(request, {{"threads", nlohmann::json::array()}});
            return;
        }
        respond(request, {{"threads", nlohmann::json::array({
                {{"id", main_thread_id}, {"name", "SQF-VM main context"}},
        })}});
    }

    void debug_adapter::join_finished_execution() {
        if (m_execution_thread.joinable() && !m_execution_running.load(std::memory_order_acquire))
            m_execution_thread.join();
    }

    ::sqf::runtime::frame *debug_adapter::find_frame(int frame_id) {
        if (!m_runtime || !m_stopped.load(std::memory_order_acquire)
            || m_execution_running.load(std::memory_order_acquire) || frame_id <= 0)
            return nullptr;
        join_finished_execution();
        const auto context = m_runtime->context_active_as_shared();
        if (!context || static_cast<std::size_t>(frame_id) > context->frames_size())
            return nullptr;
        return &*(context->frames_rbegin() + (frame_id - 1));
    }

    void debug_adapter::on_stack_trace(const nlohmann::json &request) {
        const auto arguments = request.value("arguments", nlohmann::json::object());
        if (arguments.value("threadId", 0) != main_thread_id) {
            fail(request, "Unknown SQF-VM thread.");
            return;
        }
        if (!m_stopped.load(std::memory_order_acquire) || m_execution_running.load(std::memory_order_acquire)) {
            fail(request, "Stack traces are available only while execution is stopped.");
            return;
        }
        join_finished_execution();
        const auto context = m_runtime ? m_runtime->context_active_as_shared() : nullptr;
        if (!context) {
            respond(request, {{"stackFrames", nlohmann::json::array()}, {"totalFrames", 0}});
            return;
        }

        const auto total = static_cast<int>(context->frames_size());
        const auto start = std::clamp(arguments.value("startFrame", 0), 0, total);
        const auto requested_levels = arguments.value("levels", 0);
        const auto end = requested_levels <= 0 ? total : std::min(total, start + requested_levels);
        nlohmann::json frames = nlohmann::json::array();
        for (int index = start; index < end; ++index) {
            auto &frame = *(context->frames_rbegin() + index);
            auto location = frame.diag_info_from_position();
            if (index == 0 && m_last_stop_was_breakpoint.load(std::memory_order_acquire)) {
                const auto &breakpoint = m_runtime->last_breakpoint_hit();
                location.line = breakpoint.line();
                location.column = 0;
                location.path.physical = std::string(breakpoint.file());
            }
            auto name = std::string(frame.scope_name());
            if (name.empty())
                name = index == 0 ? m_program.filename().string() : "SQF frame " + std::to_string(index + 1);
            nlohmann::json dap_frame = {
                    {"id", index + 1},
                    {"name", name},
                    {"line", client_line(location.line)},
                    {"column", client_column(location.column)},
            };
            if (!location.path.physical.empty()) {
                const std::filesystem::path source(location.path.physical);
                dap_frame["source"] = {{"name", source.filename().string()}, {"path", location.path.physical}};
            }
            frames.push_back(std::move(dap_frame));
        }
        respond(request, {{"stackFrames", std::move(frames)}, {"totalFrames", total}});
    }

    int debug_adapter::create_variable_set(::sqf::runtime::frame &frame, bool globals) {
        std::vector<nlohmann::json> variables;
        auto scope = globals ? frame.globals_value_scope() : nullptr;
        auto append = [&](const std::string &name, const ::sqf::runtime::value &value) {
            variables.push_back({
                    {"name", name},
                    {"value", value.to_string_sqf()},
                    {"type", std::string(value.type().to_string())},
                    {"variablesReference", 0},
            });
        };
        if (scope) {
            for (const auto &[name, value]: *scope)
                append(name, value);
        } else {
            for (const auto &[name, value]: frame)
                append(name, value);
        }
        std::sort(variables.begin(), variables.end(), [](const auto &left, const auto &right) {
            return left["name"].template get<std::string>() < right["name"].template get<std::string>();
        });
        const auto reference = m_next_variables_reference++;
        m_variables[reference] = std::move(variables);
        return reference;
    }

    void debug_adapter::on_scopes(const nlohmann::json &request) {
        const auto frame_id = request.value("arguments", nlohmann::json::object()).value("frameId", 0);
        auto *frame = find_frame(frame_id);
        if (!frame) {
            fail(request, "Unknown or expired stack frame.");
            return;
        }
        const auto locals = create_variable_set(*frame, false);
        const auto globals = create_variable_set(*frame, true);
        respond(request, {{"scopes", nlohmann::json::array({
                {{"name", "Locals"}, {"presentationHint", "locals"},
                 {"variablesReference", locals}, {"expensive", false}},
                {{"name", "Mission Namespace"}, {"presentationHint", "globals"},
                 {"variablesReference", globals}, {"expensive", false}},
        })}});
    }

    void debug_adapter::on_variables(const nlohmann::json &request) {
        if (!m_stopped.load(std::memory_order_acquire)) {
            fail(request, "Variable references expire when execution resumes.");
            return;
        }
        const auto arguments = request.value("arguments", nlohmann::json::object());
        const auto reference = arguments.value("variablesReference", 0);
        const auto found = m_variables.find(reference);
        if (found == m_variables.end()) {
            fail(request, "Unknown or expired variablesReference.");
            return;
        }
        const auto total = static_cast<int>(found->second.size());
        const auto start = std::clamp(arguments.value("start", 0), 0, total);
        const auto requested_count = arguments.value("count", 0);
        const auto end = requested_count <= 0 ? total : std::min(total, start + requested_count);
        nlohmann::json variables = nlohmann::json::array();
        for (int index = start; index < end; ++index)
            variables.push_back(found->second[static_cast<std::size_t>(index)]);
        respond(request, {{"variables", std::move(variables)}});
    }

    void debug_adapter::on_execution(const nlohmann::json &request) {
        const auto arguments = request.value("arguments", nlohmann::json::object());
        if (arguments.value("threadId", 0) != main_thread_id) {
            fail(request, "Unknown SQF-VM thread.");
            return;
        }
        if (!m_runtime || !m_stopped.load(std::memory_order_acquire)
            || m_execution_running.load(std::memory_order_acquire)) {
            fail(request, "SQF-VM is not stopped.");
            return;
        }
        const auto command = request.value("command", "continue");
        if (command == "continue")
            respond(request, {{"allThreadsContinued", true}});
        else
            respond(request);
        // Pick up any setBreakpoints request that arrived while execution was
        // running, including one staged just after the worker reached a stop.
        apply_breakpoints();
        invalidate_handles();
        m_stopped.store(false, std::memory_order_release);
        start_execution(command);
    }

    void debug_adapter::start_execution(const std::string &command) {
        join_finished_execution();
        m_pause_requested.store(false, std::memory_order_release);
        m_execution_running.store(true, std::memory_order_release);
        m_execution_thread = std::thread(&debug_adapter::execution_worker, this, command);
    }

    void debug_adapter::execution_worker(std::string command) {
        const auto context = m_runtime->context_active_as_shared();
        std::optional<std::pair<std::string, std::size_t>> starting_location;
        std::size_t starting_depth = context ? context->frames_size() : 0;
        if (context && !context->empty()) {
            const auto location = context->current_frame().diag_info_from_position();
            starting_location = {{location.path.physical, location.line}};
        }

        const bool resume_from_breakpoint =
                m_last_stop_was_breakpoint.exchange(false, std::memory_order_acq_rel);
        if (resume_from_breakpoint) {
            const auto &last = m_runtime->last_breakpoint_hit();
            starting_location = {{std::string(last.file()), last.line()}};
        }
        std::vector<std::size_t> disabled_breakpoints;
        if (resume_from_breakpoint && starting_location.has_value()) {
            auto &breakpoints = m_runtime->breakpoints();
            for (std::size_t index = 0; index < breakpoints.size(); ++index) {
                if (breakpoints[index].file() == starting_location->first
                    && breakpoints[index].line() == starting_location->second
                    && breakpoints[index].is_enabled()) {
                    breakpoints[index].disable();
                    disabled_breakpoints.push_back(index);
                }
            }
        }

        auto execute = [&](::sqf::runtime::runtime::action action) {
            return m_runtime->execute(action);
        };
        bool halted_during_resume = false;
        if (command == "stepOut") {
            execute(::sqf::runtime::runtime::action::leave_scope);
            halted_during_resume = m_runtime->is_halt_requested();
        } else if (command == "stepIn" || command == "next") {
            bool reached_starting_line = !resume_from_breakpoint;
            execute(::sqf::runtime::runtime::action::line_step);
            halted_during_resume = m_runtime->is_halt_requested();
            // Runtime line_step compares full instruction diagnostics. Continue
            // stepping while only the instruction/column changed on the same line.
            for (std::size_t guard = 0; guard < 10000 && !halted_during_resume; ++guard) {
                const auto active = m_runtime->context_active_as_shared();
                if (!active || active->empty() || m_runtime->runtime_state() == ::sqf::runtime::runtime::state::empty)
                    break;
                if (command == "next" && active->frames_size() > starting_depth) {
                    execute(::sqf::runtime::runtime::action::leave_scope);
                    halted_during_resume = m_runtime->is_halt_requested();
                    continue;
                }
                const auto current = active->current_frame().diag_info_from_position();
                if (!starting_location.has_value())
                    break;
                const bool on_starting_line = current.path.physical == starting_location->first
                                              && current.line == starting_location->second;
                if (on_starting_line)
                    reached_starting_line = true;
                else if (reached_starting_line)
                    break;
                execute(::sqf::runtime::runtime::action::line_step);
                halted_during_resume = m_runtime->is_halt_requested();
            }
        } else if (resume_from_breakpoint) {
            // Breakpoint handling rewinds the instruction. Move off the hit source
            // line with its matching breakpoints disabled, then restore them before
            // normal execution so a later visit can still stop.
            bool reached_breakpoint_line = false;
            for (std::size_t guard = 0; guard < 10000 && starting_location.has_value(); ++guard) {
                execute(::sqf::runtime::runtime::action::assembly_step);
                if (m_runtime->is_halt_requested()) {
                    halted_during_resume = true;
                    break;
                }
                const auto active = m_runtime->context_active_as_shared();
                if (!active || active->empty() || m_runtime->runtime_state() == ::sqf::runtime::runtime::state::empty)
                    break;
                const auto current = active->current_frame().diag_info_from_position();
                const bool on_breakpoint_line = current.path.physical == starting_location->first
                                                && current.line == starting_location->second;
                if (on_breakpoint_line)
                    reached_breakpoint_line = true;
                else if (reached_breakpoint_line)
                    break;
            }
        }

        for (const auto index: disabled_breakpoints) {
            if (index < m_runtime->breakpoints().size())
                m_runtime->breakpoints()[index].enable();
        }
        if (command == "continue" && !halted_during_resume) {
            const auto active = m_runtime->context_active_as_shared();
            if (active && !active->empty())
                execute(::sqf::runtime::runtime::action::start);
        }

        const auto state = m_runtime->runtime_state();
        m_execution_running.store(false, std::memory_order_release);
        if (state == ::sqf::runtime::runtime::state::empty) {
            m_last_stop_was_breakpoint.store(false, std::memory_order_release);
            const auto exit_code = m_runtime->exit_code().value_or(0);
            event("exited", {{"exitCode", exit_code}});
            emit_terminated(exit_code);
            return;
        }

        std::string reason = "step";
        nlohmann::json body = {
                {"threadId", main_thread_id},
                {"allThreadsStopped", true},
        };
        if (state == ::sqf::runtime::runtime::state::halted_error) {
            reason = "exception";
            body["description"] = "SQF-VM stopped after a runtime error.";
        } else if (m_pause_requested.load(std::memory_order_acquire)) {
            reason = "pause";
        } else if (m_runtime->is_halt_requested()) {
            const auto &last = m_runtime->last_breakpoint_hit();
            reason = "breakpoint";
            std::lock_guard lock(m_breakpoints_mutex);
            for (const auto &[_, records]: m_active_breakpoints) {
                for (const auto &record: records) {
                    if (record.file == last.file() && record.runtime_line == last.line())
                        body["hitBreakpointIds"].push_back(record.id);
                    }
                }
        }
        m_last_stop_was_breakpoint.store(reason == "breakpoint", std::memory_order_release);
        // Activate breakpoint edits that were staged during this run only after
        // the hit has been classified against the snapshot that was executing.
        apply_breakpoints();
        invalidate_handles();
        m_stopped.store(true, std::memory_order_release);
        body["reason"] = reason;
        event("stopped", std::move(body));
    }

    void debug_adapter::on_pause(const nlohmann::json &request) {
        const auto arguments = request.value("arguments", nlohmann::json::object());
        if (arguments.value("threadId", 0) != main_thread_id || !m_runtime) {
            fail(request, "Unknown SQF-VM thread.");
            return;
        }
        respond(request);
        if (m_execution_running.load(std::memory_order_acquire)) {
            m_pause_requested.store(true, std::memory_order_release);
            // The worker publishes execution_running just before execute(start),
            // which clears an old halt request. Wait for its running state so an
            // immediate pause cannot be lost in that handoff.
            while (m_execution_running.load(std::memory_order_acquire)
                   && m_runtime->runtime_state() != ::sqf::runtime::runtime::state::running)
                std::this_thread::yield();
            if (m_execution_running.load(std::memory_order_acquire))
                m_runtime->request_halt();
        }
    }

    void debug_adapter::on_disconnect(const nlohmann::json &request, bool) {
        respond(request);
        stop_runtime();
        emit_terminated();
        m_should_exit.store(true, std::memory_order_release);
    }

    void debug_adapter::stop_runtime() {
        if (!m_runtime)
            return;
        if (m_execution_running.load(std::memory_order_acquire)) {
            // As with pause, do not issue stop before execute(start) has cleared
            // the previous run's flags or the worker could run forever while join
            // waits below.
            while (m_execution_running.load(std::memory_order_acquire)
                   && m_runtime->runtime_state() != ::sqf::runtime::runtime::state::running)
                std::this_thread::yield();
            if (m_execution_running.load(std::memory_order_acquire))
                (void) m_runtime->execute(::sqf::runtime::runtime::action::stop);
        }
        if (m_execution_thread.joinable())
            m_execution_thread.join();
        m_execution_running.store(false, std::memory_order_release);
        if (m_runtime->runtime_state() != ::sqf::runtime::runtime::state::empty)
            (void) m_runtime->execute(::sqf::runtime::runtime::action::abort);
        m_runtime.reset();
        m_stopped.store(false, std::memory_order_release);
        invalidate_handles();
    }

    void debug_adapter::emit_terminated(int) {
        bool expected = false;
        if (m_terminated_sent.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
            event("terminated");
    }

    void debug_adapter::invalidate_handles() {
        std::lock_guard lock(m_session_mutex);
        m_variables.clear();
        m_next_variables_reference = 1;
    }

    int debug_adapter::client_line(std::size_t runtime_line) const {
        if (m_client_lines_start_at_one)
            return static_cast<int>(std::max<std::size_t>(1, runtime_line));
        return runtime_line == 0 ? 0 : static_cast<int>(runtime_line - 1);
    }

    int debug_adapter::client_column(std::size_t runtime_column) const {
        if (m_client_columns_start_at_one)
            return static_cast<int>(runtime_column + 1);
        return static_cast<int>(runtime_column);
    }
}
