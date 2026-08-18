#include "../dap_transport.hpp"

#include <iostream>
#include <sstream>
#include <string>

namespace {
    std::string frame(const std::string &body, const std::string &newline = "\r\n") {
        return "Content-Length: " + std::to_string(body.size()) + newline + newline + body;
    }

    bool require(bool condition, const char *message) {
        if (!condition)
            std::cerr << message << '\n';
        return condition;
    }
}

int main() {
    const auto valid = R"({"seq":7,"type":"request","command":"threads"})";
    const auto invalid_header_body = std::string{"body-that-must-be-drained"};
    const auto invalid_header = "Content-Length: " + std::to_string(invalid_header_body.size())
                                + "\r\nMissing-Separator\r\n\r\n" + invalid_header_body;
    std::istringstream input(frame("not-json") + invalid_header + frame(valid, "\n"));
    std::ostringstream output;
    sqfvm::dap::transport transport(input, output);

    const auto parsed = transport.read();
    if (!require(parsed.has_value(), "valid frame after malformed JSON was not read")
        || !require((*parsed)["command"] == "threads", "wrong DAP frame was read"))
        return 1;
    if (!require(!transport.read().has_value(), "EOF was not reported"))
        return 1;

    transport.send({{"type", "event"}, {"event", "initialized"}});
    const auto written = output.str();
    return require(written.find("Content-Length: ") == 0, "missing DAP Content-Length header")
           && require(written.find("\r\n\r\n") != std::string::npos, "DAP output is not CRLF framed")
           && require(written.find("\"seq\":1") != std::string::npos, "outgoing DAP sequence was not assigned")
           ? 0 : 1;
}
