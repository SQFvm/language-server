#ifndef SQFVM_LANGUAGE_SERVER_LSP_JSONRPC_HPP
#define SQFVM_LANGUAGE_SERVER_LSP_JSONRPC_HPP

#include <algorithm>
#include <atomic>
#include <charconv>
#include <condition_variable>
#include <cctype>
#include <cstdint>
#include <exception>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "nlohmann/json.hpp"

#ifdef _DEBUG
#define JSONRPC_DUMP_CHAT_TO_FILE
#endif
#ifdef JSONRPC_DUMP_CHAT_TO_FILE
#include <filesystem>
#include <fstream>
#endif

class jsonrpc {
    static constexpr size_t buffersize = 1024 * 4;
    static constexpr size_t max_content_length = 64 * 1024 * 1024;
    static constexpr size_t max_header_line_length = 8 * 1024;
    static constexpr size_t max_header_block_length = 64 * 1024;
    static constexpr std::string_view newline = "\r\n";

public:
    struct rpcmessage {
        using id_type = nlohmann::json;

        std::string protocol_version;
        std::optional<id_type> id;
        std::string method;
        std::optional<nlohmann::json> result;
        std::optional<nlohmann::json> params;
        std::optional<nlohmann::json> error;

        [[maybe_unused]] rpcmessage()
                : protocol_version("2.0"), id({}), method({}), result(), params(), error() {}

        [[maybe_unused]] rpcmessage(std::optional<id_type> id, std::string method)
                : protocol_version("2.0"), id(id), method(std::move(method)), result(), params(), error() {}

        [[maybe_unused]] rpcmessage(std::optional<id_type> id, std::string method, nlohmann::json params)
                : protocol_version("2.0"), id(id), method(std::move(method)), result(), params(std::move(params)), error() {}

        [[maybe_unused]] rpcmessage(std::optional<id_type> id, nlohmann::json result)
                : protocol_version("2.0"), id(id), method({}), result(std::move(result)), params(), error() {}

        [[nodiscard]] static rpcmessage error_response(
                std::optional<id_type> id,
                std::int64_t code,
                std::string message,
                std::optional<nlohmann::json> data = std::nullopt) {
            rpcmessage response;
            response.id = id;
            response.error = nlohmann::json{
                    {"code", code},
                    {"message", std::move(message)},
            };
            if (data.has_value())
                (*response.error)["data"] = std::move(*data);
            return response;
        }

        [[nodiscard]] nlohmann::json serialize() const {
            nlohmann::json res = {{"jsonrpc", protocol_version}};
            if (result.has_value()) {
                res["result"] = *result;
            }
            if (params.has_value()) {
                res["params"] = *params;
            }
            if (error.has_value()) {
                res["error"] = *error;
            }
            if (id.has_value()) {
                res["id"] = id.value();
            }
            if (!method.empty()) {
                res["method"] = method;
            }
            return res;
        }

        static rpcmessage deserialize(const nlohmann::json &json) {
            rpcmessage res;
            res.protocol_version = json.contains("jsonrpc") ? json["jsonrpc"].get<std::string>() : std::string();
            if (json.contains("id")) {
                if (json["id"].is_string() || json["id"].is_number_integer()) {
                    // JSON-RPC requires responses to echo the request ID with the
                    // same JSON type and value. Keep the parsed JSON scalar rather
                    // than coercing string or signed IDs into a native counter.
                    res.id = json["id"];
                } else {
                    res.id = std::nullopt;
                }
            } else {
                res.id = std::nullopt;
            }
            res.method = json.contains("method") ? json["method"].get<std::string>() : std::string();
            res.result = json.contains("result") ? json["result"] : std::optional<nlohmann::json>{};
            res.params = json.contains("params") ? json["params"] : std::optional<nlohmann::json>{};
            res.error = json.contains("error") ? json["error"] : std::optional<nlohmann::json>{};
            return res;
        }
    };

    struct rpcframe {
        enum class header_kind {
            other,
            content_length
        };
        struct header_value_pair {
            std::string key;
            std::string value;
            header_kind kind = header_kind::other;
        };
        std::vector<header_value_pair> headers;
        rpcmessage message;
    };

    enum destruct_strategy {
        detach,
        join
    };

    enum parse_error_strategy {
        exception,
        skip
    };

    using mthd = std::function<void(jsonrpc &jsonrpc, const rpcmessage &msg)>;
    using response_handler = std::function<void(const rpcmessage &msg)>;

private:
    struct shared_state {
        shared_state(
                std::istream &input,
                std::ostream &output,
                parse_error_strategy error_strategy)
                : in(&input), out(&output), parse_strategy(error_strategy) {}

        std::istream *in;
        std::ostream *out;
        parse_error_strategy parse_strategy;
        std::atomic<size_t> counter{0};
        std::atomic_bool read_stop{false};

        std::mutex read_mutex;
        std::condition_variable read_cv;
        std::queue<rpcframe> qin;
        bool read_finished = false;
        bool wait_interrupted = false;
        std::exception_ptr read_error;

        std::mutex write_mutex;
        std::condition_variable write_cv;
        std::queue<rpcframe> qout;
        bool write_stopping = false;
        std::exception_ptr write_error;

        std::mutex response_mutex;
        std::unordered_map<size_t, response_handler> response_handlers;
    };

    enum class line_read_result {
        line,
        eof,
        too_long
    };

    std::shared_ptr<shared_state> m_state;
    destruct_strategy m_destruct_strategy;
    std::thread m_read_thread;
    std::thread m_write_thread;
    std::unordered_map<std::string, mthd> m_methods;

public:
    jsonrpc(
            std::istream &sin,
            std::ostream &sout,
            destruct_strategy destruct,
            parse_error_strategy parse_error)
            : m_state(std::make_shared<shared_state>(sin, sout, parse_error)),
              m_destruct_strategy(destruct) {
        // Workers capture only fully constructed shared state. This also keeps that
        // state alive when a blocking reader has to be detached during shutdown.
        m_read_thread = std::thread(&jsonrpc::method_read, m_state);
        m_write_thread = std::thread(&jsonrpc::method_write, m_state);
    }

    ~jsonrpc() noexcept {
        stop_workers();
    }

    jsonrpc(const jsonrpc &) = delete;
    jsonrpc &operator=(const jsonrpc &) = delete;

    jsonrpc(jsonrpc &&source) noexcept
            : m_state(std::move(source.m_state)),
              m_destruct_strategy(source.m_destruct_strategy),
              m_read_thread(std::move(source.m_read_thread)),
              m_write_thread(std::move(source.m_write_thread)),
              m_methods(std::move(source.m_methods)) {}

    jsonrpc &operator=(jsonrpc &&) = delete;

    void register_method(const std::string &name, mthd callback) {
        m_methods[name] = std::move(callback);
    }

    size_t next_request_id() {
        return m_state->counter.fetch_add(1, std::memory_order_relaxed);
    }

    // Attempts to handle a single input frame.
    // Returns true if a frame was dequeued and false if not.
    bool handle_single_message() {
        rpcframe frame;
        {
            std::lock_guard lock(m_state->read_mutex);
            if (m_state->qin.empty()) {
                if (m_state->read_finished && m_state->read_error) {
                    std::rethrow_exception(m_state->read_error);
                }
                return false;
            }
            frame = std::move(m_state->qin.front());
            m_state->qin.pop();
        }

        // Responses to server-initiated requests have no method and must not be
        // treated as unknown client requests (which would create an error loop).
        if (frame.message.method.empty()
            && (frame.message.result.has_value() || frame.message.error.has_value())) {
            response_handler handler;
            if (frame.message.id.has_value()) {
                std::optional<size_t> local_id;
                if (frame.message.id->is_number_unsigned()) {
                    const auto id = frame.message.id->get<std::uint64_t>();
                    if (id <= std::numeric_limits<size_t>::max())
                        local_id = static_cast<size_t>(id);
                } else if (frame.message.id->is_number_integer()) {
                    const auto id = frame.message.id->get<std::int64_t>();
                    if (id >= 0 && static_cast<std::uint64_t>(id) <= std::numeric_limits<size_t>::max())
                        local_id = static_cast<size_t>(id);
                }
                if (local_id.has_value()) {
                    std::lock_guard response_lock(m_state->response_mutex);
                    auto pending = m_state->response_handlers.find(*local_id);
                    if (pending != m_state->response_handlers.end()) {
                        handler = std::move(pending->second);
                        m_state->response_handlers.erase(pending);
                    }
                }
            }
            if (handler) {
                try {
                    handler(frame.message);
                } catch (...) {
                    // A response callback is local bookkeeping and must not bring
                    // down the transport after the peer already completed its request.
                }
            }
            return true;
        }

        const auto iter = m_methods.find(frame.message.method);
        if (iter == m_methods.end()) {
            if (frame.message.id.has_value()) {
                send(rpcmessage::error_response(
                        frame.message.id,
                        -32601,
                        "Method not found",
                        nlohmann::json{{"method", frame.message.method}}));
            }
            return true;
        }
        try {
            iter->second(*this, frame.message);
        } catch (const std::exception &exception) {
            if (frame.message.id.has_value()) {
                send(rpcmessage::error_response(
                        frame.message.id,
                        -32603,
                        "Internal error",
                        nlohmann::json{
                                {"method", frame.message.method},
                                {"exception", exception.what()},
                        }));
            }
        } catch (...) {
            if (frame.message.id.has_value()) {
                send(rpcmessage::error_response(
                        frame.message.id,
                        -32603,
                        "Internal error",
                        nlohmann::json{{"method", frame.message.method}}));
            }
        }
        return true;
    }

    // Blocks until a frame, EOF, a parser failure, or an explicit wake-up.
    // Returns true when a frame is ready to be handled.
    bool wait_for_message() {
        std::unique_lock lock(m_state->read_mutex);
        m_state->read_cv.wait(lock, [&] {
            return !m_state->qin.empty()
                   || m_state->read_finished
                   || m_state->wait_interrupted;
        });
        m_state->wait_interrupted = false;
        if (!m_state->qin.empty()) {
            return true;
        }
        if (m_state->read_error) {
            std::rethrow_exception(m_state->read_error);
        }
        return false;
    }

    [[nodiscard]] bool input_exhausted() const {
        std::lock_guard lock(m_state->read_mutex);
        return m_state->read_finished && m_state->qin.empty();
    }

    void interrupt_wait() {
        {
            std::lock_guard lock(m_state->read_mutex);
            m_state->wait_interrupted = true;
        }
        m_state->read_cv.notify_all();
    }

    void send(const rpcmessage &msg) {
        rpcframe frame;
        frame.message = msg;
        frame.headers.push_back({"Content-Type", "application/vscode-jsonrpc; charset=utf-8",
                                 rpcframe::header_kind::other});
        {
            std::lock_guard lock(m_state->write_mutex);
            if (m_state->write_error) {
                std::rethrow_exception(m_state->write_error);
            }
            if (m_state->write_stopping) {
                return;
            }
            m_state->qout.push(std::move(frame));
        }
        m_state->write_cv.notify_one();
    }

    size_t send_request(
            std::string method,
            nlohmann::json params,
            response_handler handler) {
        const auto id = next_request_id();
        {
            std::lock_guard response_lock(m_state->response_mutex);
            m_state->response_handlers.emplace(id, std::move(handler));
        }
        try {
            send({id, std::move(method), std::move(params)});
        } catch (...) {
            std::lock_guard response_lock(m_state->response_mutex);
            m_state->response_handlers.erase(id);
            throw;
        }
        return id;
    }

private:
    static bool ascii_iequals(std::string_view left, std::string_view right) {
        if (left.size() != right.size()) {
            return false;
        }
        for (size_t i = 0; i < left.size(); ++i) {
            const auto l = static_cast<unsigned char>(left[i]);
            const auto r = static_cast<unsigned char>(right[i]);
            if (std::tolower(l) != std::tolower(r)) {
                return false;
            }
        }
        return true;
    }

    static std::string_view trim_ascii_space(std::string_view value) {
        while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
            value.remove_prefix(1);
        }
        while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
            value.remove_suffix(1);
        }
        return value;
    }

    static line_read_result read_header_line(shared_state &state, std::string &line) {
        line.clear();
        bool too_long = false;
        char character = 0;
        while (state.in->get(character)) {
            if (character == '\n') {
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                return too_long ? line_read_result::too_long : line_read_result::line;
            }
            if (line.size() < max_header_line_length) {
                line.push_back(character);
            } else {
                too_long = true;
            }
        }
        return line_read_result::eof;
    }

    static bool report_parse_error(shared_state &state, const std::string &message) {
        if (state.parse_strategy == parse_error_strategy::exception) {
            throw std::runtime_error(message);
        }
        return false;
    }

    static bool read_frame(const std::shared_ptr<shared_state> &state) {
        std::optional<size_t> content_length;
        size_t header_block_length = 0;
        bool valid_headers = true;
        std::string line;

        while (!state->read_stop.load(std::memory_order_relaxed)) {
            const auto line_result = read_header_line(*state, line);
            if (line_result == line_read_result::eof) {
                return false;
            }
            header_block_length += line.size() + 2;
            if (line_result == line_read_result::too_long
                || header_block_length > max_header_block_length) {
                valid_headers = report_parse_error(*state, "JSON-RPC header block is too large");
            }
            if (line.empty()) {
                break;
            }

            const auto separator = line.find(':');
            if (separator == std::string::npos) {
                valid_headers = report_parse_error(*state, "Malformed JSON-RPC header") && valid_headers;
                continue;
            }

            const auto name = trim_ascii_space(std::string_view(line).substr(0, separator));
            const auto value = trim_ascii_space(std::string_view(line).substr(separator + 1));
            if (!ascii_iequals(name, "Content-Length")) {
                continue;
            }
            if (content_length.has_value()) {
                valid_headers = report_parse_error(*state, "Duplicate Content-Length header") && valid_headers;
                continue;
            }

            size_t parsed_length = 0;
            const auto parse_result = std::from_chars(
                    value.data(), value.data() + value.size(), parsed_length);
            if (value.empty()
                || parse_result.ec != std::errc{}
                || parse_result.ptr != value.data() + value.size()) {
                valid_headers = report_parse_error(*state, "Failed to parse Content-Length") && valid_headers;
                continue;
            }
            content_length = parsed_length;
        }

        if (state->read_stop.load(std::memory_order_relaxed)) {
            return false;
        }
        if (!valid_headers || !content_length.has_value()) {
            if (!content_length.has_value()) {
                report_parse_error(*state, "No Content-Length header passed");
            }
            return true;
        }
        if (*content_length > max_content_length) {
            report_parse_error(*state, "JSON-RPC message exceeds the 64 MiB limit");
            // Without accepting an unbounded body, the stream cannot be safely
            // resynchronized. Treat an oversized frame as the end of this input.
            return false;
        }

        std::string body(*content_length, '\0');
        size_t offset = 0;
        while (offset < body.size()) {
            const auto chunk_size = std::min(buffersize, body.size() - offset);
            state->in->read(body.data() + offset, static_cast<std::streamsize>(chunk_size));
            const auto read_count = state->in->gcount();
            if (read_count <= 0) {
                return false;
            }
            offset += static_cast<size_t>(read_count);
        }

#ifdef JSONRPC_DUMP_CHAT_TO_FILE
        {
            std::fstream dump("jsonrpc-read-dump.txt", std::fstream::out | std::fstream::app);
            if (dump.good()) {
                dump << "Content-Length: " << body.size() << newline << newline << body;
            }
        }
#endif

        try {
            auto parsed = nlohmann::json::parse(body);
            rpcframe frame;
            frame.message = rpcmessage::deserialize(parsed);
            {
                std::lock_guard lock(state->read_mutex);
                state->qin.push(std::move(frame));
            }
            state->read_cv.notify_one();
        } catch (...) {
            if (state->parse_strategy == parse_error_strategy::exception) {
                throw;
            }
            // A known-length malformed body can be skipped without losing frame
            // synchronization. Continue with the next header block.
        }
        return true;
    }

    static void method_read(std::shared_ptr<shared_state> state) noexcept {
        try {
            while (!state->read_stop.load(std::memory_order_relaxed) && read_frame(state)) {
            }
        } catch (...) {
            std::lock_guard lock(state->read_mutex);
            state->read_error = std::current_exception();
        }
        {
            std::lock_guard lock(state->read_mutex);
            state->read_finished = true;
        }
        state->read_cv.notify_all();
    }

    static void write_frame(shared_state &state, const rpcframe &frame) {
        const auto dumped = frame.message.serialize().dump();
        *state.out << "Content-Length: " << dumped.size() << newline;
        for (const auto &header: frame.headers) {
            if (header.kind != rpcframe::header_kind::content_length) {
                *state.out << header.key << ": " << header.value << newline;
            }
        }
        *state.out << newline << dumped;
        state.out->flush();
        if (!state.out->good()) {
            throw std::runtime_error("Failed to write JSON-RPC frame");
        }

#ifdef JSONRPC_DUMP_CHAT_TO_FILE
        std::fstream dump("jsonrpc-write-dump.txt", std::fstream::out | std::fstream::app);
        if (dump.good()) {
            dump << "Content-Length: " << dumped.size() << newline << newline << dumped;
        }
#endif
    }

    static void method_write(std::shared_ptr<shared_state> state) noexcept {
        try {
            while (true) {
                rpcframe frame;
                {
                    std::unique_lock lock(state->write_mutex);
                    state->write_cv.wait(lock, [&] {
                        return state->write_stopping || !state->qout.empty();
                    });
                    if (state->qout.empty()) {
                        if (state->write_stopping) {
                            return;
                        }
                        continue;
                    }
                    frame = std::move(state->qout.front());
                    state->qout.pop();
                }
                write_frame(*state, frame);
            }
        } catch (...) {
            std::lock_guard lock(state->write_mutex);
            state->write_error = std::current_exception();
            while (!state->qout.empty()) {
                state->qout.pop();
            }
        }
    }

    void stop_workers() noexcept {
        if (!m_state) {
            return;
        }

        m_state->read_stop.store(true, std::memory_order_relaxed);
        interrupt_wait();
        {
            std::lock_guard lock(m_state->write_mutex);
            m_state->write_stopping = true;
        }
        m_state->write_cv.notify_all();

        if (m_write_thread.joinable()) {
            // The writer exits only after every queued response/notification has
            // been written, regardless of the reader destruction strategy.
            m_write_thread.join();
        }
        if (m_read_thread.joinable()) {
            if (m_destruct_strategy == destruct_strategy::join) {
                m_read_thread.join();
            } else {
                m_read_thread.detach();
            }
        }
        m_state.reset();
    }
};

#endif // SQFVM_LANGUAGE_SERVER_LSP_JSONRPC_HPP
