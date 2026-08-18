#pragma once

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <istream>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace sqfvm::dap {
    class transport {
        static constexpr std::size_t max_content_length = 64 * 1024 * 1024;
        static constexpr std::size_t max_header_line_length = 8 * 1024;
        static constexpr std::size_t max_header_block_length = 64 * 1024;

        enum class line_result {
            line,
            eof,
            too_long,
        };

        std::istream &m_input;
        std::ostream &m_output;
        std::mutex m_output_mutex;
        std::atomic<std::int64_t> m_next_sequence{1};

        static line_result read_line(std::istream &input, std::string &line) {
            line.clear();
            bool too_long = false;
            char character = 0;
            while (input.get(character)) {
                if (character == '\n') {
                    if (!line.empty() && line.back() == '\r')
                        line.pop_back();
                    return too_long ? line_result::too_long : line_result::line;
                }
                if (line.size() < max_header_line_length)
                    line.push_back(character);
                else
                    too_long = true;
            }
            return line_result::eof;
        }

        static std::string_view trim(std::string_view value) {
            while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())))
                value.remove_prefix(1);
            while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())))
                value.remove_suffix(1);
            return value;
        }

        static bool ascii_iequals(std::string_view left, std::string_view right) {
            if (left.size() != right.size())
                return false;
            for (std::size_t i = 0; i < left.size(); ++i) {
                if (std::tolower(static_cast<unsigned char>(left[i]))
                    != std::tolower(static_cast<unsigned char>(right[i])))
                    return false;
            }
            return true;
        }

        static bool discard(std::istream &input, std::size_t length) {
            char buffer[4096];
            while (length > 0) {
                const auto requested = static_cast<std::streamsize>(std::min(length, sizeof(buffer)));
                input.read(buffer, requested);
                const auto count = input.gcount();
                if (count <= 0)
                    return false;
                length -= static_cast<std::size_t>(count);
            }
            return true;
        }

    public:
        transport(std::istream &input, std::ostream &output) : m_input(input), m_output(output) {}

        transport(const transport &) = delete;
        transport &operator=(const transport &) = delete;

        std::optional<nlohmann::json> read() {
            while (true) {
                std::optional<std::size_t> content_length;
                std::size_t header_size = 0;
                bool header_valid = true;
                std::string line;

                while (true) {
                    const auto result = read_line(m_input, line);
                    if (result == line_result::eof)
                        return std::nullopt;
                    header_size += line.size() + 2;
                    if (result == line_result::too_long || header_size > max_header_block_length)
                        header_valid = false;
                    if (line.empty())
                        break;

                    const auto separator = line.find(':');
                    if (separator == std::string::npos) {
                        header_valid = false;
                        continue;
                    }
                    const auto name = trim(std::string_view(line).substr(0, separator));
                    const auto value = trim(std::string_view(line).substr(separator + 1));
                    if (!ascii_iequals(name, "Content-Length"))
                        continue;
                    if (content_length.has_value()) {
                        header_valid = false;
                        continue;
                    }

                    std::size_t parsed = 0;
                    const auto parse_result = std::from_chars(value.data(), value.data() + value.size(), parsed);
                    if (value.empty() || parse_result.ec != std::errc{}
                        || parse_result.ptr != value.data() + value.size()) {
                        header_valid = false;
                        continue;
                    }
                    content_length = parsed;
                }

                if (!header_valid) {
                    // Once Content-Length is known, consume the invalid frame body
                    // before scanning for another header. Otherwise body bytes can
                    // be mistaken for header lines and desynchronize the stream.
                    if (content_length.has_value()) {
                        if (*content_length > max_content_length || !discard(m_input, *content_length))
                            return std::nullopt;
                    }
                    continue;
                }
                if (!content_length.has_value())
                    continue;
                if (*content_length > max_content_length)
                    return std::nullopt;

                std::string body(*content_length, '\0');
                std::size_t offset = 0;
                while (offset < body.size()) {
                    m_input.read(body.data() + offset,
                                 static_cast<std::streamsize>(body.size() - offset));
                    const auto count = m_input.gcount();
                    if (count <= 0)
                        return std::nullopt;
                    offset += static_cast<std::size_t>(count);
                }

                try {
                    auto message = nlohmann::json::parse(body);
                    if (message.is_object())
                        return message;
                } catch (const nlohmann::json::exception &) {
                    // A known-length malformed body can be skipped without losing
                    // synchronization with the next DAP frame.
                }
            }
        }

        void send(nlohmann::json message) {
            std::lock_guard lock(m_output_mutex);
            // Allocate sequence numbers under the same lock as the write so wire
            // order and DAP sequence order remain identical across worker threads.
            message["seq"] = m_next_sequence.fetch_add(1, std::memory_order_relaxed);
            const auto body = message.dump();
            m_output << "Content-Length: " << body.size() << "\r\n\r\n" << body;
            m_output.flush();
        }
    };
}
