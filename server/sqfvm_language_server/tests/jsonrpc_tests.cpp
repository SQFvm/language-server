#include "../lsp/jsonrpc.hpp"
#include "../lsp/data/file_events.hpp"

#include <iostream>
#include <sstream>
#include <string>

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
    return 0;
}
