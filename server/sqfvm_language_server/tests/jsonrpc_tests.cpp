#include "../lsp/jsonrpc.hpp"
#include "../lsp/data/file_events.hpp"
#include "../lsp/lspserver.hpp"
#include "../analysis_scheduler.hpp"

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
                {"capabilities", nlohmann::json::object()},
                {"trace", "messages"},
        });
        return identified.clientInfo.has_value()
               && identified.clientInfo->name == "test-client"
               && !identified.clientInfo->version.has_value()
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
    if (!initialize_accepts_protocol_nulls_and_optional_client_fields()) {
        std::cerr << "Initialize null/optional-field regression failed.\n";
        return 3;
    }
    if (!analysis_requests_are_coalesced_and_stale_publication_is_rejected()) {
        std::cerr << "Analysis coalescing/stale-publication regression failed.\n";
        return 4;
    }
    if (!analysis_scheduler_stops_cleanly()) {
        std::cerr << "Analysis scheduler shutdown regression failed.\n";
        return 5;
    }
    return 0;
}
