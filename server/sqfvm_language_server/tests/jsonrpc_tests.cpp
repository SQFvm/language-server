#include "../lsp/jsonrpc.hpp"
#include "../lsp/data/file_events.hpp"
#include "../lsp/lspserver.hpp"
#include "../lsp/server.hpp"
#include "../analysis_scheduler.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {
    std::string frame(const std::string &body) {
        return "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }

    std::vector<nlohmann::json> parse_framed_messages(const std::string &framed) {
        std::vector<nlohmann::json> messages;
        std::size_t cursor = 0;
        while (cursor < framed.size()) {
            const auto header_end = framed.find("\r\n\r\n", cursor);
            if (header_end == std::string::npos)
                return {};
            const auto content_length_start = framed.find("Content-Length:", cursor);
            if (content_length_start == std::string::npos || content_length_start > header_end)
                return {};
            const auto value_start = content_length_start + std::string_view{"Content-Length:"}.size();
            const auto value_end = framed.find("\r\n", value_start);
            if (value_end == std::string::npos || value_end > header_end)
                return {};
            const auto length = static_cast<std::size_t>(std::stoull(
                    framed.substr(value_start, value_end - value_start)));
            const auto body_start = header_end + 4;
            if (length > framed.size() - body_start)
                return {};
            messages.push_back(nlohmann::json::parse(framed.substr(body_start, length)));
            cursor = body_start + length;
        }
        return messages;
    }

    class throwing_request_server final : public lsp::server {
    public:
        using lsp::server::server;

    protected:
        lsp::data::initialize_result on_initialize(const lsp::data::initialize_params &) override {
            return {};
        }

        void after_initialize(const lsp::data::initialize_params &) override {
            throw std::runtime_error("post-initialize failure");
        }

        void on_shutdown() override {
        }

        std::optional<lsp::data::completion_list> on_textDocument_completion(
                const lsp::data::completion_params &) override {
            throw std::runtime_error("completion failure");
        }
    };

    bool jsonrpc_recovers_and_drains() {
        const auto malformed = frame("{");
        const auto valid = frame(R"({"jsonrpc":"2.0","id":7,"method":"echo","params":{"value":42}})");
        std::stringstream input(malformed + valid);
        std::stringstream output;
        bool called = false;

        {
            jsonrpc source(input, output, jsonrpc::join, jsonrpc::skip);
            jsonrpc rpc(std::move(source));
            rpc.register_method("echo", [&](jsonrpc &transport, const jsonrpc::rpcmessage &message) {
                called = true;
                transport.send({message.id, message.params.value()});
            });

            while (!rpc.input_exhausted()) {
                while (rpc.handle_single_message()) {
                }
                if (!rpc.input_exhausted())
                    rpc.wait_for_message();
            }
            while (rpc.handle_single_message()) {
            }
        }

        const auto written = output.str();
        return called
               && written.find("Content-Length:") != std::string::npos
               && written.find("\r\n\r\n") != std::string::npos
               && written.find("\"id\":7") != std::string::npos
               && written.find("\"value\":42") != std::string::npos;
    }

    bool thrown_requests_receive_structured_errors_once() {
        const auto initialize = frame(R"({"jsonrpc":"2.0","id":11,"method":"initialize","params":{"processId":null,"rootUri":null,"capabilities":{},"workspaceFolders":null}})");
        const auto completion = frame(R"({"jsonrpc":"2.0","id":12,"method":"textDocument/completion","params":{"textDocument":{"uri":"file:///A:/project/test.sqf"},"position":{"line":0,"character":0}}})");
        std::stringstream input(initialize + completion);
        std::stringstream output;
        {
            throwing_request_server server(jsonrpc(input, output, jsonrpc::join, jsonrpc::skip));
            server.listen();
        }

        const auto messages = parse_framed_messages(output.str());
        const auto initialize_responses = std::count_if(messages.begin(), messages.end(), [](const auto &message) {
            return message.value("id", 0) == 11;
        });
        const auto completion_error = std::find_if(messages.begin(), messages.end(), [](const auto &message) {
            return message.value("id", 0) == 12 && message.contains("error");
        });
        if (initialize_responses != 1 || completion_error == messages.end())
            return false;
        const auto &error = (*completion_error)["error"];
        return !completion_error->contains("result")
               && error.value("code", 0) == -32603
               && error.value("message", "") == "Internal error"
               && error.contains("data")
               && error["data"].value("method", "") == "textDocument/completion"
               && error["data"].value("exception", "") == "completion failure";
    }

    bool unknown_requests_receive_method_not_found() {
        std::stringstream input(frame(R"({"jsonrpc":"2.0","id":19,"method":"sqfvm/notImplemented","params":{}})"));
        std::stringstream output;
        {
            jsonrpc rpc(input, output, jsonrpc::join, jsonrpc::skip);
            while (!rpc.input_exhausted()) {
                while (rpc.handle_single_message()) {
                }
                if (!rpc.input_exhausted())
                    rpc.wait_for_message();
            }
        }
        const auto messages = parse_framed_messages(output.str());
        return messages.size() == 1
               && messages.front().value("id", 0) == 19
               && messages.front()["error"].value("code", 0) == -32601;
    }

    bool request_ids_preserve_their_json_type_and_value() {
        const auto numeric_string = frame(
                R"({"jsonrpc":"2.0","id":"1","method":"sqfvm/notImplemented","params":{}})");
        const auto nonnumeric_string = frame(
                R"({"jsonrpc":"2.0","id":"client-request-alpha","method":"sqfvm/notImplemented","params":{}})");
        const auto signed_integer = frame(
                R"({"jsonrpc":"2.0","id":-7,"method":"sqfvm/notImplemented","params":{}})");
        std::stringstream input(numeric_string + nonnumeric_string + signed_integer);
        std::stringstream output;
        {
            jsonrpc rpc(input, output, jsonrpc::join, jsonrpc::skip);
            while (!rpc.input_exhausted()) {
                while (rpc.handle_single_message()) {
                }
                if (!rpc.input_exhausted())
                    rpc.wait_for_message();
            }
        }

        const auto messages = parse_framed_messages(output.str());
        return messages.size() == 3
               && messages[0]["id"].is_string()
               && messages[0]["id"] == "1"
               && messages[1]["id"].is_string()
               && messages[1]["id"] == "client-request-alpha"
               && messages[2]["id"].is_number_integer()
               && messages[2]["id"] == -7;
    }

    bool server_request_responses_are_not_treated_as_requests() {
        std::stringstream input(frame(R"({"jsonrpc":"2.0","id":0,"result":{"accepted":true}})"));
        std::stringstream output;
        bool callback_called = false;
        {
            jsonrpc rpc(input, output, jsonrpc::join, jsonrpc::skip);
            rpc.send_request("window/workDoneProgress/create", {{"token", "test"}}, [&](const auto &message) {
                callback_called = message.result.has_value()
                                  && message.result->value("accepted", false);
            });
            while (!rpc.input_exhausted()) {
                while (rpc.handle_single_message()) {
                }
                if (!rpc.input_exhausted())
                    rpc.wait_for_message();
            }
        }
        const auto requests = parse_framed_messages(output.str());
        return callback_called
               && requests.size() == 1
               && requests.front().value("method", "") == "window/workDoneProgress/create"
               && !requests.front().contains("error");
    }

    bool watched_file_payload_is_validated() {
        const auto parsed = lsp::data::did_change_watched_files_params::from_json({
                {"changes", nlohmann::json::array({
                        {{"uri", "file:///A:/project/test.sqf"}, {"type", 2}},
                })},
        });
        if (parsed.changes.size() != 1
            || parsed.changes.front().type != lsp::data::file_change_type::Changed) {
            return false;
        }

        try {
            (void) lsp::data::did_change_watched_files_params::from_json({
                    {"changes", nlohmann::json::array({
                            {{"uri", "file:///A:/project/test.sqf"}, {"type", 4}},
                    })},
            });
        } catch (const std::invalid_argument &) {
            return true;
        }
        return false;
    }

    bool initialize_accepts_protocol_nulls_and_optional_client_fields() {
        const auto minimal = lsp::data::initialize_params::from_json({
                {"processId", nullptr},
                {"rootUri", nullptr},
                {"capabilities", nlohmann::json::object()},
                {"workspaceFolders", nullptr},
        });
        if (minimal.processId.has_value()
            || minimal.clientInfo.has_value()
            || minimal.rootUri.has_value()
            || minimal.workspace_folders.has_value()
            || minimal.trace != lsp::data::trace_mode::off) {
            return false;
        }

        const auto identified = lsp::data::initialize_params::from_json({
                {"processId", 123},
                {"clientInfo", {{"name", "test-client"}}},
                {"capabilities", {{"window", {{"workDoneProgress", true}}}}},
                {"trace", "messages"},
        });
        return identified.clientInfo.has_value()
               && identified.clientInfo->name == "test-client"
               && !identified.clientInfo->version.has_value()
               && identified.capabilities.window.has_value()
               && identified.capabilities.window->workDoneProgress.value_or(false)
               && identified.trace == lsp::data::trace_mode::message;
    }

    bool analysis_requests_are_coalesced_and_stale_publication_is_rejected() {
        using namespace std::chrono_literals;
        std::mutex mutex;
        std::condition_variable condition;
        bool first_started = false;
        bool release_first = false;
        std::vector<sqfvm::language_server::analysis_scheduler::generation_t> executed;
        std::vector<sqfvm::language_server::analysis_scheduler::generation_t> committed;
        std::vector<sqfvm::language_server::analysis_scheduler::generation_t> published;

        sqfvm::language_server::analysis_scheduler *scheduler_ptr = nullptr;
        sqfvm::language_server::analysis_scheduler scheduler([&](auto generation) {
            {
                std::unique_lock lock(mutex);
                executed.push_back(generation);
                if (executed.size() == 1) {
                    first_started = true;
                    condition.notify_all();
                    condition.wait(lock, [&] { return release_first; });
                }
            }
            scheduler_ptr->run_if_current(generation, [&] {
                std::lock_guard lock(mutex);
                committed.push_back(generation);
            });
            scheduler_ptr->run_if_current(generation, [&] {
                std::lock_guard lock(mutex);
                published.push_back(generation);
                condition.notify_all();
            });
        });
        scheduler_ptr = &scheduler;

        const auto first = scheduler.schedule();
        {
            std::unique_lock lock(mutex);
            if (!condition.wait_for(lock, 2s, [&] { return first_started; }))
                return false;
        }

        sqfvm::language_server::analysis_scheduler::generation_t newest{};
        for (int i = 0; i < 100; ++i)
            newest = scheduler.schedule();
        {
            std::lock_guard lock(mutex);
            release_first = true;
        }
        condition.notify_all();

        {
            std::unique_lock lock(mutex);
            if (!condition.wait_for(lock, 2s, [&] { return published.size() == 1; }))
                return false;
        }
        scheduler.stop();

        std::lock_guard lock(mutex);
        return first != newest
               && executed.size() == 2
               && executed.front() == first
               && executed.back() == newest
               && committed.size() == 1
               && committed.front() == newest
               && published.size() == 1
               && published.front() == newest;
    }

    bool analysis_scheduler_stops_cleanly() {
        using namespace std::chrono_literals;
        std::mutex mutex;
        std::condition_variable condition;
        int calls = 0;
        sqfvm::language_server::analysis_scheduler scheduler([&](auto) {
            std::lock_guard lock(mutex);
            ++calls;
            condition.notify_all();
        });
        (void) scheduler.schedule();
        {
            std::unique_lock lock(mutex);
            if (!condition.wait_for(lock, 2s, [&] { return calls == 1; }))
                return false;
        }
        scheduler.stop();
        (void) scheduler.schedule();
        std::this_thread::sleep_for(20ms);
        std::lock_guard lock(mutex);
        return calls == 1;
    }
}

int main() {
    if (!jsonrpc_recovers_and_drains()) {
        std::cerr << "JSON-RPC recovery/drain regression failed.\n";
        return 1;
    }
    if (!watched_file_payload_is_validated()) {
        std::cerr << "Watched-file payload validation regression failed.\n";
        return 2;
    }
    if (!thrown_requests_receive_structured_errors_once()) {
        std::cerr << "Structured JSON-RPC handler error regression failed.\n";
        return 3;
    }
    if (!unknown_requests_receive_method_not_found()) {
        std::cerr << "JSON-RPC method-not-found regression failed.\n";
        return 4;
    }
    if (!server_request_responses_are_not_treated_as_requests()) {
        std::cerr << "JSON-RPC response dispatch regression failed.\n";
        return 5;
    }
    if (!request_ids_preserve_their_json_type_and_value()) {
        std::cerr << "JSON-RPC request ID preservation regression failed.\n";
        return 9;
    }
    if (!initialize_accepts_protocol_nulls_and_optional_client_fields()) {
        std::cerr << "Initialize null/optional-field regression failed.\n";
        return 6;
    }
    if (!analysis_requests_are_coalesced_and_stale_publication_is_rejected()) {
        std::cerr << "Analysis coalescing/stale-publication regression failed.\n";
        return 7;
    }
    if (!analysis_scheduler_stops_cleanly()) {
        std::cerr << "Analysis scheduler shutdown regression failed.\n";
        return 8;
    }
    return 0;
}
