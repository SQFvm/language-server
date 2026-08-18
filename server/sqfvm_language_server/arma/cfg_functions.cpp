#include "cfg_functions.hpp"

#include <algorithm>
#include <cctype>
#include <string_view>

#include <parser/config/config_parser.hpp>
#include <parser/config/parser.tab.hh>
#include <parser/config/tokenizer.hpp>

namespace sqfvm::language_server::arma {
    namespace {
        using astkind = ::sqf::parser::config::bison::astkind;
        using astnode = ::sqf::parser::config::bison::astnode;
        using token = ::sqf::parser::config::tokenizer::token;

        struct class_view {
            const astnode *name{};
            const astnode *body{};
        };

        [[nodiscard]] bool iequal_ascii(std::string_view left, std::string_view right) {
            if (left.size() != right.size())
                return false;
            return std::equal(left.begin(), left.end(), right.begin(), [](unsigned char lhs, unsigned char rhs) {
                return std::tolower(lhs) == std::tolower(rhs);
            });
        }

        [[nodiscard]] std::optional<class_view> as_class(const astnode &node) {
            switch (node.kind) {
                case astkind::CLASS:
                    if (node.children.size() >= 2)
                        return class_view{&node.children[0], &node.children[1]};
                    break;
                case astkind::CLASS_EXT:
                    if (node.children.size() >= 3)
                        return class_view{&node.children[0], &node.children[2]};
                    break;
                default:
                    break;
            }
            return std::nullopt;
        }

        [[nodiscard]] std::vector<class_view> child_classes(const astnode &node) {
            std::vector<class_view> result;
            for (const auto &child: node.children) {
                if (auto class_node = as_class(child); class_node.has_value())
                    result.push_back(*class_node);
            }
            return result;
        }

        [[nodiscard]] source_range range_of(const token &value) {
            return {
                    .path = value.path == nullptr ? std::filesystem::path{} : std::filesystem::path(*value.path),
                    .line = value.line,
                    .column = value.column,
                    .offset = value.offset,
                    .length = value.contents.length(),
            };
        }

        [[nodiscard]] std::string unquote_config_string(std::string_view value) {
            if (value.size() < 2
                || !((value.front() == '"' && value.back() == '"')
                     || (value.front() == '\'' && value.back() == '\''))) {
                return std::string(value);
            }

            const auto quote = value.front();
            value.remove_prefix(1);
            value.remove_suffix(1);
            std::string result;
            result.reserve(value.size());
            for (std::size_t index = 0; index < value.size(); ++index) {
                result.push_back(value[index]);
                if (value[index] == quote && index + 1 < value.size() && value[index + 1] == quote)
                    ++index;
            }
            return result;
        }

        struct field_value {
            std::string value;
            source_range range;
        };

        [[nodiscard]] std::optional<field_value> find_field(
                const astnode &class_body,
                std::string_view field_name) {
            for (const auto &child: class_body.children) {
                if (child.kind != astkind::FIELD || child.children.size() < 2)
                    continue;
                const auto &name_node = child.children[0];
                if (!iequal_ascii(name_node.token.contents, field_name))
                    continue;
                const auto &value_node = child.children[1];
                if (value_node.kind != astkind::STRING
                    && value_node.kind != astkind::IDENT
                    && value_node.kind != astkind::ANYSTRING)
                    return std::nullopt;

                if (value_node.kind == astkind::ANYSTRING) {
                    if (value_node.children.empty())
                        return std::nullopt;
                    const auto &first = value_node.children.front().token;
                    const auto &last = value_node.children.back().token;
                    const auto start = first.contents.data();
                    const auto end = last.contents.data() + last.contents.length();
                    return field_value{
                            std::string(start, end),
                            source_range{
                                    .path = first.path == nullptr ? std::filesystem::path{} : std::filesystem::path(*first.path),
                                    .line = first.line,
                                    .column = first.column,
                                    .offset = first.offset,
                                    .length = static_cast<std::size_t>(end - start),
                            }};
                }

                return field_value{unquote_config_string(value_node.token.contents), range_of(value_node.token)};
            }
            return std::nullopt;
        }

        [[nodiscard]] std::string path_join(std::string_view left, std::string_view right) {
            std::string result(left);
            std::replace(result.begin(), result.end(), '\\', '/');
            while (!result.empty() && result.back() == '/')
                result.pop_back();

            std::string suffix(right);
            std::replace(suffix.begin(), suffix.end(), '\\', '/');
            while (!suffix.empty() && suffix.front() == '/')
                suffix.erase(suffix.begin());

            if (result.empty())
                return suffix;
            if (suffix.empty())
                return result;
            result.push_back('/');
            result.append(suffix);
            return result;
        }

        void collect_cfg_functions_class(
                cfg_functions_catalog &catalog,
                const class_view &cfg_functions) {
            for (const auto &tag_class: child_classes(*cfg_functions.body)) {
                auto tag = std::string(tag_class.name->token.contents);
                if (const auto configured_tag = find_field(*tag_class.body, "tag"); configured_tag.has_value())
                    tag = configured_tag->value;

                for (const auto &category_class: child_classes(*tag_class.body)) {
                    const auto category = std::string(category_class.name->token.contents);
                    const auto category_file = find_field(*category_class.body, "file");

                    if (catalog.source_kind == config_source_kind::addon && !category_file.has_value()) {
                        catalog.issues.push_back({
                                .kind = cfg_functions_issue_kind::addon_category_file_required,
                                .range = range_of(category_class.name->token),
                                .message = "CfgFunctions categories declared in config.cpp require a 'file' attribute "
                                           "that identifies the addon path.",
                                .replacement = std::nullopt,
                        });
                    }

                    for (const auto &function_class: child_classes(*category_class.body)) {
                        const auto name = std::string(function_class.name->token.contents);
                        const auto function_file = find_field(*function_class.body, "file");
                        const auto configured_extension = find_field(*function_class.body, "ext");
                        auto extension = configured_extension.has_value() ? configured_extension->value : ".sqf";
                        if (!extension.empty() && extension.front() != '.')
                            extension.insert(extension.begin(), '.');

                        if (!iequal_ascii(extension, ".sqf") && !iequal_ascii(extension, ".fsm")) {
                            catalog.issues.push_back({
                                    .kind = cfg_functions_issue_kind::unsupported_extension,
                                    .range = configured_extension->range,
                                    .message = "CfgFunctions 'ext' must be either '.sqf' or '.fsm'.",
                                    .replacement = std::string{"\".sqf\""},
                            });
                        }

                        std::string script_path;
                        if (function_file.has_value()) {
                            script_path = function_file->value;
                            std::replace(script_path.begin(), script_path.end(), '\\', '/');
                        } else {
                            std::string category_path;
                            if (category_file.has_value()) {
                                category_path = category_file->value;
                            } else if (catalog.source_kind == config_source_kind::mission) {
                                category_path = path_join("Functions", category);
                            } else {
                                category_path = category;
                            }
                            script_path = path_join(category_path, "fn_" + name + extension);
                        }

                        catalog.functions.push_back({
                                .qualified_name = tag + "_fnc_" + name,
                                .tag = tag,
                                .category = category,
                                .name = name,
                                .script_path = std::move(script_path),
                                .extension = std::move(extension),
                                .category_file_explicit = category_file.has_value(),
                                .function_file_explicit = function_file.has_value(),
                                .declaration = range_of(function_class.name->token),
                                .extension_value = configured_extension.has_value()
                                                   ? std::optional(configured_extension->range)
                                                   : std::nullopt,
                        });
                    }
                }
            }
        }

        void collect_root_classes(cfg_functions_catalog &catalog, const astnode &node) {
            // Only NA/STATEMENTS are transparent parser structure at the config
            // root. Never descend through an unrelated class body: a nested class
            // named CfgFunctions is not Arma's global CfgFunctions registry.
            if (node.kind != astkind::NA && node.kind != astkind::STATEMENTS)
                return;
            for (const auto &child: node.children) {
                if (auto candidate = as_class(child);
                    candidate.has_value() && iequal_ascii(candidate->name->token.contents, "CfgFunctions")) {
                    collect_cfg_functions_class(catalog, *candidate);
                } else if (child.kind == astkind::NA || child.kind == astkind::STATEMENTS) {
                    collect_root_classes(catalog, child);
                }
            }
        }
    }

    std::optional<cfg_functions_catalog> parse_cfg_functions(
            Logger &logger,
            std::string preprocessed_text,
            const std::filesystem::path &source_path,
            config_source_kind source_kind) {
        ::sqf::parser::config::parser actual_parser(logger);
        ::sqf::parser::config::tokenizer tokenizer(
                preprocessed_text.begin(), preprocessed_text.end(), source_path.string());
        ::sqf::parser::config::bison::astnode root;
        ::sqf::parser::config::bison::parser parser(tokenizer, root, actual_parser);
        if (parser.parse() != 0)
            return std::nullopt;

        cfg_functions_catalog catalog{
                .source_kind = source_kind,
                .source_path = source_path,
        };
        collect_root_classes(catalog, root);
        return catalog;
    }

    config_source_kind config_source_kind_from_path(const std::filesystem::path &source_path) {
        auto extension = source_path.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
            return static_cast<char>(std::tolower(value));
        });
        return extension == ".ext" ? config_source_kind::mission : config_source_kind::addon;
    }

    std::optional<std::filesystem::path> local_mission_script_path(
            const cfg_functions_catalog &catalog,
            const cfg_function &function) {
        if (catalog.source_kind != config_source_kind::mission || function.script_path.empty())
            return std::nullopt;

        auto local_path = function.script_path;
        std::replace(local_path.begin(), local_path.end(), '\\', '/');
        const std::filesystem::path relative_path(local_path);
        const bool has_windows_drive = local_path.size() >= 2
                                       && std::isalpha(static_cast<unsigned char>(local_path[0]))
                                       && local_path[1] == ':';
        if (relative_path.empty()
            || has_windows_drive
            || relative_path.is_absolute()
            || relative_path.has_root_name()
            || relative_path.has_root_directory())
            return std::nullopt;

        const auto mission_root = catalog.source_path.parent_path().lexically_normal();
        const auto candidate = (mission_root / relative_path).lexically_normal();
        const auto normalized_relative = relative_path.lexically_normal();
        if (!normalized_relative.empty() && *normalized_relative.begin() == "..")
            return std::nullopt;
        auto root_it = mission_root.begin();
        auto candidate_it = candidate.begin();
        for (; root_it != mission_root.end(); ++root_it, ++candidate_it) {
            if (candidate_it == candidate.end())
                return std::nullopt;
#if defined(_WIN32)
            auto root_component = root_it->string();
            auto candidate_component = candidate_it->string();
            std::transform(root_component.begin(), root_component.end(), root_component.begin(), [](unsigned char value) {
                return static_cast<char>(std::tolower(value));
            });
            std::transform(candidate_component.begin(), candidate_component.end(), candidate_component.begin(), [](unsigned char value) {
                return static_cast<char>(std::tolower(value));
            });
            if (root_component != candidate_component)
                return std::nullopt;
#else
            if (*root_it != *candidate_it)
                return std::nullopt;
#endif
        }
        return candidate;
    }
}
