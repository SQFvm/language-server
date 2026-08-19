#include "cfg_functions.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include <parser/config/config_parser.hpp>
#include <parser/config/parser.tab.hh>
#include <parser/config/tokenizer.hpp>

namespace sqfvm::language_server::arma {
    namespace {
        using astkind = ::sqf::parser::config::bison::astkind;
        using astnode = ::sqf::parser::config::bison::astnode;
        using token = ::sqf::parser::config::tokenizer::token;

        struct class_view {
            const astnode *node{};
            const astnode *name{};
            const astnode *base{};
            const astnode *body{};
        };

        struct resolved_class {
            const std::vector<class_view> *scope{};
            std::vector<std::size_t> lineage;

            [[nodiscard]] const class_view &declaration() const {
                return (*scope)[lineage.back()];
            }
        };

        [[nodiscard]] std::string lowercase_ascii(std::string_view value) {
            std::string result(value);
            std::transform(result.begin(), result.end(), result.begin(), [](unsigned char character) {
                return static_cast<char>(std::tolower(character));
            });
            return result;
        }

        [[nodiscard]] bool iequal_ascii(std::string_view left, std::string_view right) {
            return left.size() == right.size()
                   && std::equal(left.begin(), left.end(), right.begin(), [](unsigned char lhs, unsigned char rhs) {
                       return std::tolower(lhs) == std::tolower(rhs);
                   });
        }

        [[nodiscard]] std::optional<class_view> as_class(const astnode &node) {
            switch (node.kind) {
                case astkind::CLASS_DEF:
                    if (!node.children.empty())
                        return class_view{&node, &node.children[0], nullptr, nullptr};
                    break;
                case astkind::CLASS_DEF_EXT:
                    if (node.children.size() >= 2)
                        return class_view{&node, &node.children[0], &node.children[1], nullptr};
                    break;
                case astkind::CLASS:
                    if (node.children.size() >= 2)
                        return class_view{&node, &node.children[0], nullptr, &node.children[1]};
                    break;
                case astkind::CLASS_EXT:
                    if (node.children.size() >= 3)
                        return class_view{&node, &node.children[0], &node.children[1], &node.children[2]};
                    break;
                default:
                    break;
            }
            return std::nullopt;
        }

        void append_root_classes(const astnode &node, std::vector<class_view> &scope) {
            if (node.kind != astkind::NA && node.kind != astkind::STATEMENTS)
                return;
            for (const auto &child: node.children) {
                if (auto candidate = as_class(child); candidate.has_value())
                    scope.push_back(*candidate);
                else if (child.kind == astkind::NA || child.kind == astkind::STATEMENTS)
                    append_root_classes(child, scope);
            }
        }

        void append_body_classes(const astnode &body, std::vector<class_view> &scope) {
            for (const auto &child: body.children) {
                if (auto candidate = as_class(child); candidate.has_value()) {
                    scope.push_back(*candidate);
                } else if (child.kind == astkind::DELETE_CLASS && !child.children.empty()) {
                    const auto deleted_name = child.children.front().token.contents;
                    scope.erase(
                            std::remove_if(scope.begin(), scope.end(), [&](const auto &existing) {
                                return iequal_ascii(existing.name->token.contents, deleted_name);
                            }),
                            scope.end());
                }
            }
        }

        [[nodiscard]] std::optional<std::size_t> find_previous_class(
                const std::vector<class_view> &scope,
                std::size_t before,
                std::string_view name) {
            while (before > 0) {
                --before;
                if (iequal_ascii(scope[before].name->token.contents, name))
                    return before;
            }
            return std::nullopt;
        }

        void resolve_lineage(
                const std::vector<class_view> &scope,
                std::size_t index,
                std::unordered_set<std::size_t> &visiting,
                std::vector<std::size_t> &lineage) {
            if (!visiting.insert(index).second)
                return;

            const auto &current = scope[index];
            std::optional<std::size_t> inherited;
            if (current.base != nullptr) {
                inherited = find_previous_class(scope, index, current.base->token.contents);
            } else {
                // Reopening a class in a later config statement augments the logical
                // class. Model the earlier declaration as an implicit base layer.
                inherited = find_previous_class(scope, index, current.name->token.contents);
            }
            if (inherited.has_value())
                resolve_lineage(scope, *inherited, visiting, lineage);

            lineage.push_back(index);
            visiting.erase(index);
        }

        [[nodiscard]] resolved_class resolve_class(
                const std::vector<class_view> &scope,
                std::size_t index) {
            resolved_class result{.scope = &scope};
            std::unordered_set<std::size_t> visiting;
            resolve_lineage(scope, index, visiting, result.lineage);
            return result;
        }

        [[nodiscard]] std::vector<resolved_class> effective_classes(
                const std::vector<class_view> &scope) {
            std::unordered_map<std::string, std::size_t> last_by_name;
            for (std::size_t index = 0; index < scope.size(); ++index)
                last_by_name[lowercase_ascii(scope[index].name->token.contents)] = index;

            std::vector<resolved_class> result;
            result.reserve(last_by_name.size());
            for (std::size_t index = 0; index < scope.size(); ++index) {
                const auto key = lowercase_ascii(scope[index].name->token.contents);
                if (last_by_name.at(key) == index)
                    result.push_back(resolve_class(scope, index));
            }
            return result;
        }

        [[nodiscard]] std::vector<class_view> child_scope(const resolved_class &parent) {
            std::vector<class_view> result;
            for (const auto index: parent.lineage) {
                const auto *body = (*parent.scope)[index].body;
                if (body != nullptr)
                    append_body_classes(*body, result);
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

        [[nodiscard]] std::optional<field_value> value_of(const astnode &value_node) {
            if (value_node.kind == astkind::STRING
                || value_node.kind == astkind::IDENT
                || value_node.kind == astkind::NUMBER_DECIMAL
                || value_node.kind == astkind::NUMBER_HEXADECIMAL) {
                return field_value{unquote_config_string(value_node.token.contents), range_of(value_node.token)};
            }
            if (value_node.kind != astkind::ANYSTRING || value_node.children.empty())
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

        [[nodiscard]] std::optional<field_value> find_field(
                const resolved_class &class_node,
                std::string_view field_name) {
            for (auto layer = class_node.lineage.rbegin(); layer != class_node.lineage.rend(); ++layer) {
                const auto *body = (*class_node.scope)[*layer].body;
                if (body == nullptr)
                    continue;
                for (auto child = body->children.rbegin(); child != body->children.rend(); ++child) {
                    if (child->kind != astkind::FIELD || child->children.size() < 2
                        || !iequal_ascii(child->children[0].token.contents, field_name)) {
                        continue;
                    }
                    return value_of(child->children[1]);
                }
            }
            return std::nullopt;
        }

        [[nodiscard]] std::optional<double> find_number_field(
                const resolved_class &class_node,
                std::string_view field_name) {
            const auto field = find_field(class_node, field_name);
            if (!field.has_value())
                return std::nullopt;
            try {
                std::size_t consumed{};
                const auto number = std::stod(field->value, &consumed);
                if (consumed != field->value.size())
                    return std::nullopt;
                return number;
            } catch (...) {
                return std::nullopt;
            }
        }

        [[nodiscard]] bool find_boolean_field(
                const resolved_class &class_node,
                std::string_view field_name) {
            if (const auto number = find_number_field(class_node, field_name); number.has_value())
                return *number != 0.0;
            if (const auto field = find_field(class_node, field_name); field.has_value())
                return iequal_ascii(field->value, "true");
            return false;
        }

        void append_array_values(const astnode &array, std::vector<std::string> &values) {
            if (array.kind != astkind::ARRAY)
                return;
            for (const auto &child: array.children) {
                if (const auto value = value_of(child); value.has_value())
                    values.push_back(value->value);
            }
        }

        [[nodiscard]] std::vector<std::string> find_array_field(
                const resolved_class &class_node,
                std::string_view field_name) {
            std::vector<std::string> result;
            for (const auto layer: class_node.lineage) {
                const auto *body = (*class_node.scope)[layer].body;
                if (body == nullptr)
                    continue;
                for (const auto &child: body->children) {
                    if ((child.kind != astkind::FIELD_ARRAY && child.kind != astkind::FIELD_ARRAY_APPEND)
                        || child.children.size() < 2
                        || !iequal_ascii(child.children[0].token.contents, field_name)) {
                        continue;
                    }
                    if (child.kind == astkind::FIELD_ARRAY)
                        result.clear();
                    append_array_values(child.children[1], result);
                }
            }
            return result;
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
                const resolved_class &cfg_functions) {
            const auto tag_scope = child_scope(cfg_functions);
            for (const auto &tag_class: effective_classes(tag_scope)) {
                auto tag = std::string(tag_class.declaration().name->token.contents);
                if (const auto configured_tag = find_field(tag_class, "tag"); configured_tag.has_value())
                    tag = configured_tag->value;

                const auto category_scope = child_scope(tag_class);
                for (const auto &category_class: effective_classes(category_scope)) {
                    const auto category = std::string(category_class.declaration().name->token.contents);
                    const auto category_file = find_field(category_class, "file");
                    const auto required_addons = find_array_field(category_class, "requiredAddons");

                    if (catalog.source_kind == config_source_kind::addon && !category_file.has_value()) {
                        catalog.issues.push_back({
                                .kind = cfg_functions_issue_kind::addon_category_file_required,
                                .range = range_of(category_class.declaration().name->token),
                                .message = "CfgFunctions categories declared in config.cpp require a 'file' attribute "
                                           "that identifies the addon path.",
                                .replacement = std::nullopt,
                        });
                    }

                    const auto function_scope = child_scope(category_class);
                    for (const auto &function_class: effective_classes(function_scope)) {
                        const auto name = std::string(function_class.declaration().name->token.contents);
                        const auto function_file = find_field(function_class, "file");
                        const auto configured_extension = find_field(function_class, "ext");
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

                        std::optional<int> header_type;
                        if (const auto header_field = find_field(function_class, "headerType");
                            header_field.has_value()) {
                            const auto header_number = find_number_field(function_class, "headerType");
                            if (header_number.has_value()
                                && (*header_number == -1.0 || *header_number == 0.0 || *header_number == 1.0)) {
                                header_type = static_cast<int>(*header_number);
                            } else {
                                catalog.issues.push_back({
                                        .kind = cfg_functions_issue_kind::invalid_header_type,
                                        .range = header_field->range,
                                        .message = "CfgFunctions 'headerType' must be -1, 0, or 1.",
                                        .replacement = std::string{"0"},
                                });
                            }
                        }
                        cfg_function function{
                                .qualified_name = tag + "_fnc_" + name,
                                .tag = tag,
                                .category = category,
                                .name = name,
                                .script_path = std::move(script_path),
                                .extension = std::move(extension),
                                .required_addons = required_addons,
                                .pre_init = find_boolean_field(function_class, "preInit"),
                                .post_init = find_boolean_field(function_class, "postInit"),
                                .pre_start = find_boolean_field(function_class, "preStart"),
                                .recompile = find_boolean_field(function_class, "recompile"),
                                .header_type = header_type,
                                .category_file_explicit = category_file.has_value(),
                                .function_file_explicit = function_file.has_value(),
                                .declaration = range_of(function_class.declaration().name->token),
                                .extension_value = configured_extension.has_value()
                                                   ? std::optional(configured_extension->range)
                                                   : std::nullopt,
                        };
                        const auto existing = std::find_if(
                                catalog.functions.begin(), catalog.functions.end(), [&](const auto &candidate) {
                                    return iequal_ascii(candidate.qualified_name, function.qualified_name);
                                });
                        if (existing == catalog.functions.end())
                            catalog.functions.push_back(std::move(function));
                        else
                            *existing = std::move(function);
                    }
                }
            }
        }

        void collect_cfg_patches_class(
                cfg_functions_catalog &catalog,
                const resolved_class &cfg_patches) {
            const auto patch_scope = child_scope(cfg_patches);
            for (const auto &patch_class: effective_classes(patch_scope)) {
                cfg_patch patch{
                        .name = std::string(patch_class.declaration().name->token.contents),
                        .required_addons = find_array_field(patch_class, "requiredAddons"),
                        .units = find_array_field(patch_class, "units"),
                        .weapons = find_array_field(patch_class, "weapons"),
                        .required_version = find_number_field(patch_class, "requiredVersion"),
                        .skip_when_missing_dependencies = find_boolean_field(
                                patch_class, "skipWhenMissingDependencies"),
                        .declaration = range_of(patch_class.declaration().name->token),
                };
                if (const auto root_class = find_field(patch_class, "addonRootClass"); root_class.has_value())
                    patch.addon_root_class = root_class->value;
                catalog.patches.push_back(std::move(patch));
            }
        }

        [[nodiscard]] std::filesystem::path normalized_absolute(const std::filesystem::path &path) {
            std::error_code error;
            auto result = std::filesystem::absolute(path, error);
            return (error ? path : result).lexically_normal();
        }

        [[nodiscard]] bool path_component_equal(
                const std::filesystem::path &left,
                const std::filesystem::path &right) {
#if defined(_WIN32)
            return iequal_ascii(left.string(), right.string());
#else
            return left == right;
#endif
        }

        [[nodiscard]] bool path_is_same_or_descendant(
                const std::filesystem::path &candidate,
                const std::filesystem::path &root) {
            auto candidate_it = candidate.begin();
            for (auto root_it = root.begin(); root_it != root.end(); ++root_it, ++candidate_it) {
                if (candidate_it == candidate.end() || !path_component_equal(*candidate_it, *root_it))
                    return false;
            }
            return true;
        }

        [[nodiscard]] std::optional<std::string> read_virtual_root(
                const std::filesystem::path &marker) {
            std::ifstream stream(marker, std::ios::binary);
            std::string value;
            if (!stream || !std::getline(stream, value))
                return std::nullopt;
            const auto first = value.find_first_not_of(" \t\r\n");
            if (first == std::string::npos)
                return std::nullopt;
            const auto last = value.find_last_not_of(" \t\r\n");
            value = value.substr(first, last - first + 1);
            std::replace(value.begin(), value.end(), '\\', '/');
            while (!value.empty() && value.front() == '/')
                value.erase(value.begin());
            while (!value.empty() && value.back() == '/')
                value.pop_back();
            return value.empty() ? std::nullopt : std::optional<std::string>{std::move(value)};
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
        std::vector<class_view> root_scope;
        append_root_classes(root, root_scope);
        for (const auto &root_class: effective_classes(root_scope)) {
            const auto name = root_class.declaration().name->token.contents;
            if (iequal_ascii(name, "CfgFunctions"))
                collect_cfg_functions_class(catalog, root_class);
            else if (iequal_ascii(name, "CfgPatches"))
                collect_cfg_patches_class(catalog, root_class);
        }
        return catalog;
    }

    config_source_kind config_source_kind_from_path(const std::filesystem::path &source_path) {
        auto extension = lowercase_ascii(source_path.extension().string());
        return extension == ".ext" ? config_source_kind::mission : config_source_kind::addon;
    }

    std::optional<pbo_virtual_mapping> find_pbo_virtual_mapping(
            const std::filesystem::path &source_path,
            const std::filesystem::path &project_root) {
        static constexpr std::string_view marker_names[] = {
                "$PBOPREFIX$",
                "$PBOPREFIX$.txt",
                "pboprefix.txt",
                "PboPrefix.txt",
                "$prefix$",
        };

        auto current = normalized_absolute(source_path).parent_path();
        auto boundary = project_root.empty() ? current : normalized_absolute(project_root);
        if (!path_is_same_or_descendant(current, boundary))
            boundary = current;

        for (;;) {
            for (const auto marker_name: marker_names) {
                const auto marker = current / marker_name;
                std::error_code status_error;
                if (!std::filesystem::is_regular_file(marker, status_error) || status_error)
                    continue;
                if (auto virtual_root = read_virtual_root(marker); virtual_root.has_value()) {
                    return pbo_virtual_mapping{
                            .physical_root = current,
                            .virtual_root = std::move(*virtual_root),
                            .marker_path = marker,
                    };
                }
            }
            if (path_component_equal(current, boundary))
                break;
            const auto parent = current.parent_path();
            if (parent.empty() || parent == current || !path_is_same_or_descendant(parent, boundary))
                break;
            current = parent;
        }
        return std::nullopt;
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
            if (candidate_it == candidate.end() || !path_component_equal(*candidate_it, *root_it))
                return std::nullopt;
        }
        return candidate;
    }
}
