//
// Created by marco.silipo on 28.08.2023.
//

#ifndef SQFVM_LANGUAGE_SERVER_SQFVM_ANALYZER_HPP
#define SQFVM_LANGUAGE_SERVER_SQFVM_ANALYZER_HPP

#include "slspp_context.hpp"
#include "file_analyzer.hpp"
#include "../sqfvm_factory.hpp"
#include <parser/preprocessor/default.h>
#include <algorithm>
#include <string_view>


namespace sqfvm::language_server::analysis {
    class sqfvm_analyzer : public file_analyzer {
        struct offset_pair {
            enum kind {
                start,
                end,
            };
            ::sqf::parser::preprocessor::impl_default::macro_resolved_data raw;
            size_t preprocessed_offset;
            enum kind kind;
        };
        std::vector<offset_pair> m_offset_pairs;
        std::vector<size_t> m_line_directive_offsets;
    protected:
        std::string m_text;
        std::string m_preprocessed_text;
        std::shared_ptr<sqf::runtime::runtime> m_runtime;
        std::shared_ptr<slspp_context> m_slspp_context;
        bool m_used_file_overlay{};

        virtual void report_diagnostic(const database::tables::t_diagnostic &diagnostic) = 0;

        virtual void macro_resolved(
                ::sqf::parser::preprocessor::impl_default::macro_resolved_data,
                ::sqf::parser::preprocessor::impl_default::macro_resolved_data,
                size_t,
                size_t,
                ::sqf::runtime::runtime &,
                ::sqf::runtime::parser::preprocessor::context &,
                ::sqf::runtime::parser::preprocessor::context &,
                const ::sqf::runtime::parser::macro &,
                const std::unordered_map<std::string, std::string> &) {};

        virtual void file_included(
                ::sqf::runtime::parser::preprocessor::context &,
                ::sqf::runtime::parser::preprocessor::context &) {};

        struct decoded_offset {
            ::sqf::parser::preprocessor::impl_default::macro_resolved_data resolved;
            std::string_view source_path;
            size_t length;
        };

        [[nodiscard]] auto offset_pair_at_or_before(size_t offset) const {
            auto it = std::upper_bound(
                    m_offset_pairs.begin(), m_offset_pairs.end(), offset,
                    [](size_t value, const offset_pair &pair) {
                        return value < pair.preprocessed_offset;
                    });
            return it == m_offset_pairs.begin() ? m_offset_pairs.end() : std::prev(it);
        }

        [[nodiscard]] bool is_offset_in_macro(size_t offset) const {
            auto it = offset_pair_at_or_before(offset);
            if (it == m_offset_pairs.end()) {
                return false;
            }
            if (it->kind == offset_pair::kind::start) {
                auto next = std::next(it);
                if (next == m_offset_pairs.end()) {
                    return false;
                }
                if (next->kind == offset_pair::kind::end && offset < next->preprocessed_offset) {
                    return true;
                }
            }
            return false;
        }

        [[nodiscard]] bool crosses_line_directive(size_t start, size_t end) const {
            if (start >= end)
                return false;
            const auto directive = std::lower_bound(
                    m_line_directive_offsets.begin(), m_line_directive_offsets.end(), start);
            return directive != m_line_directive_offsets.end() && *directive < end;
        }

        [[nodiscard]] std::optional<decoded_offset> decode_preprocessed_offset(size_t offset) const {
            auto it = offset_pair_at_or_before(offset);
            if (it == m_offset_pairs.end()) {
                return {};
            }
            if (it->kind == offset_pair::kind::start) {
                auto next = std::next(it);
                if (next == m_offset_pairs.end()) {
                    // This is an error, technically, as a start pair must always be followed by an end pair
                    return {};
                }
                if (next->kind == offset_pair::kind::end && offset < next->preprocessed_offset) {
                    // we are in the middle of a macro, return full macro as result
                    return decoded_offset{it->raw, m_file.path, next->raw.offset - it->raw.offset};
                }
                return {};
            }
            // We are after a macro. Advance from its original end by the unchanged
            // preprocessed text following it, preserving line and column changes.
            // Includes inject #line markers before their contents and when restoring
            // the parent file. Such a marker starts a new provenance segment: parser
            // token coordinates are authoritative there until another root-file
            // macro establishes a fresh offset pair.
            if (crosses_line_directive(it->preprocessed_offset, offset))
                return {};
            auto resolved = it->raw;
            const auto delta = offset - it->preprocessed_offset;
            resolved.offset += delta;
            if (it->preprocessed_offset <= m_preprocessed_text.size()
                && offset <= m_preprocessed_text.size()) {
                for (auto index = it->preprocessed_offset; index < offset; ++index) {
                    if (m_preprocessed_text[index] == '\n') {
                        ++resolved.line;
                        resolved.column = 0;
                    } else {
                        ++resolved.column;
                    }
                }
            } else {
                resolved.column += delta;
            }
            return decoded_offset{resolved, m_file.path, 0};
        }

    public:
        sqfvm_analyzer(
                const std::filesystem::path &db_path,
                database::tables::t_file file,
                sqfvm_factory &factory,
                std::string text)
                : file_analyzer(db_path, std::move(file)),
                  m_slspp_context(std::make_shared<slspp_context>()),
                  m_text(std::move(text)),
                  m_preprocessed_text({}) {
            m_runtime = factory.create([&](auto &msg) {
                auto copy = msg;
                copy.source_file_fk = m_file.id_pk;
                // Root-file macro offsets must never rewrite a diagnostic that the
                // tokenizer attributed to an included file.
                if (copy.file_fk == m_file.id_pk && !m_preprocessed_text.empty()) {
                    auto decoded = decode_preprocessed_offset(msg.offset);
                    if (decoded.has_value()) {
                        copy.line = decoded->resolved.line - /* lsp garbage random offset */ 1;
                        copy.column = decoded->resolved.column;
                        copy.offset = decoded->resolved.offset;
                        if (decoded->length != 0)
                            copy.length = decoded->length;
                    }
                }
                report_diagnostic(copy);
            }, m_context, m_slspp_context, [this](const auto &) {
                m_used_file_overlay = true;
            });
        };

        [[nodiscard]] bool uses_file_overlay() const final {
            return m_used_file_overlay;
        }

        void analyze() final;

        virtual void analyze(sqf::runtime::runtime &runtime) = 0;
    };
}

#endif //SQFVM_LANGUAGE_SERVER_SQFVM_ANALYZER_HPP
