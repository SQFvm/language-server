#include "general_visitor.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <sstream>
#include <system_error>

#include <runtime/fileio.h>

using namespace sqfvm::language_server::database::tables;
using namespace std::string_view_literals;

namespace {
    constexpr auto line_offset = -1;

    [[nodiscard]] uint64_t lsp_line(std::size_t parser_line) {
        return parser_line == 0 ? 0 : parser_line + line_offset;
    }

    [[nodiscard]] bool path_equal(
            const std::filesystem::path &left,
            const std::filesystem::path &right) {
#if defined(_WIN32)
        auto left_string = left.lexically_normal().string();
        auto right_string = right.lexically_normal().string();
        std::transform(left_string.begin(), left_string.end(), left_string.begin(), [](unsigned char value) {
            return static_cast<char>(std::tolower(value));
        });
        std::transform(right_string.begin(), right_string.end(), right_string.begin(), [](unsigned char value) {
            return static_cast<char>(std::tolower(value));
        });
        return left_string == right_string;
#else
        return left.lexically_normal() == right.lexically_normal();
#endif
    }

    [[nodiscard]] bool path_is_same_or_descendant_of(
            const std::filesystem::path &candidate,
            const std::filesystem::path &root) {
        if (root.empty())
            return false;
        const auto normalized_candidate = candidate.lexically_normal();
        const auto normalized_root = root.lexically_normal();
        auto candidate_component = normalized_candidate.begin();
        for (auto root_component = normalized_root.begin();
             root_component != normalized_root.end();
             ++root_component, ++candidate_component) {
            if (candidate_component == normalized_candidate.end()
                || !path_equal(*candidate_component, *root_component))
                return false;
        }
        return true;
    }

    [[nodiscard]] bool iequal_ascii(std::string_view left, std::string_view right) {
        if (left.size() != right.size())
            return false;
        return std::equal(left.begin(), left.end(), right.begin(), [](unsigned char lhs, unsigned char rhs) {
            return std::tolower(lhs) == std::tolower(rhs);
        });
    }

}

void sqfvm::language_server::analysis::config_ast::visitors::general_visitor::start(config_ast_analyzer &) {
    m_variables.clear();
    m_references.clear();
    m_diagnostics.clear();
    m_hovers.clear();
    m_code_actions.clear();
}

void sqfvm::language_server::analysis::config_ast::visitors::general_visitor::enter(
        config_ast_analyzer &,
        const ::sqf::parser::config::bison::astnode &,
        const std::vector<const ::sqf::parser::config::bison::astnode *> &) {
}
void sqfvm::language_server::analysis::config_ast::visitors::general_visitor::exit(
        config_ast_analyzer &,
        const ::sqf::parser::config::bison::astnode &,
        const std::vector<const ::sqf::parser::config::bison::astnode *> &) {
}

void sqfvm::language_server::analysis::config_ast::visitors::general_visitor::end(config_ast_analyzer &a) {
    const auto &catalog_optional = cfg_functions_catalog_of(a);
    if (!catalog_optional.has_value())
        return;
    const auto &catalog = *catalog_optional;
    const auto source_file_id = file_of(a).id_pk;

    const auto file_id_for = [&](const std::filesystem::path &path) {
        if (path.empty() || path_equal(path, file_of(a).path))
            return source_file_id;
        const auto target = context_of(a).db_get_file_from_path(path, true);
        return target.has_value() ? target->id_pk : source_file_id;
    };

    for (const auto &issue: catalog.issues) {
        const auto issue_file_id = file_id_for(issue.range.path);
        const char *code = "";
        switch (issue.kind) {
            case arma::cfg_functions_issue_kind::addon_category_file_required:
                code = "CFGF-002";
                break;
            case arma::cfg_functions_issue_kind::unsupported_extension:
                code = "CFGF-003";
                break;
            case arma::cfg_functions_issue_kind::invalid_header_type:
                code = "CFGF-004";
                break;
        }
        m_diagnostics.push_back({
                .file_fk = issue_file_id,
                .source_file_fk = source_file_id,
                .line = lsp_line(issue.range.line),
                .column = issue.range.column,
                .offset = issue.range.offset,
                .length = issue.range.length,
                .severity = t_diagnostic::warning,
                .message = issue.message,
                .content = {},
                .code = code,
        });

        if (!issue.replacement.has_value()
            || issue.range.path.empty()
            || !path_equal(issue.range.path, file_of(a).path)
            // The catalog is built from preprocessed text. A value originating in a
            // macro has no safe one-to-one edit range in the user's source file.
            || is_offset_in_macro(a, issue.range.offset)
            // Offset pairs currently do not retain enough include provenance to
            // translate every post-expansion location safely. Be conservative until
            // the preprocessor exposes a complete source map.
            || decode_preprocessed_offset(a, issue.range.offset).has_value())
            continue;

        code_action_tuple action{};
        action.code_action.kind = t_code_action::quick_fix;
        action.code_action.identifier = code;
        action.code_action.text = issue.kind == arma::cfg_functions_issue_kind::invalid_header_type
                                  ? "Use the default CfgFunctions header type"
                                  : "Use the supported CfgFunctions extension '.sqf'";
        action.changes.push_back({
                .operation = t_code_action_change::file_change,
                .path = issue.range.path.string(),
                .start_line = lsp_line(issue.range.line),
                .start_column = issue.range.column,
                .end_line = lsp_line(issue.range.line),
                .end_column = issue.range.column + issue.range.length,
                .content = issue.replacement,
        });
        m_code_actions.push_back(std::move(action));
    }

    auto &runtime = *runtime_of(a);
    const auto current_info = runtime.fileio().get_info(
            file_of(a).path,
            {file_of(a).path, {}, {}}).value_or(
            sqf::runtime::fileio::pathinfo{file_of(a).path, {}, {}});

    for (const auto &function: catalog.functions) {
        t_variable variable{};
        variable.id_pk = m_variables.size() + 1;
        variable.variable_name = function.qualified_name;
        variable.scope = "missionNamespace";
        m_variables.push_back(variable);

        const auto declaration_file_id = file_id_for(function.declaration.path);
        m_references.push_back({
                .id_pk = m_references.size() + 1,
                .file_fk = declaration_file_id,
                .source_file_fk = source_file_id,
                .variable_fk = variable.id_pk,
                .access = t_reference::access_flags::set,
                .line = function.declaration.line,
                .column = function.declaration.column,
                .offset = function.declaration.offset,
                .length = function.declaration.length,
                .types = t_reference::type_flags::code,
                .is_declaration = true,
                .is_magic_variable = false,
        });

        const auto resolution_root = catalog.source_kind == arma::config_source_kind::mission
                                     ? current_info
                                     : sqf::runtime::fileio::pathinfo{};
        const auto resolved = runtime.fileio().get_info(function.script_path, resolution_root);
        if (resolved.has_value()) {
            // Register editable files in the workspace database. PBO-backed paths use
            // `additional` and deliberately remain catalog-only.
            std::error_code file_status_error;
            if (resolved->additional.empty()
                && std::filesystem::is_regular_file(
                        std::filesystem::path(resolved->physical), file_status_error)
                && !file_status_error) {
                context_of(a).db_get_file_from_path(resolved->physical, true);
            }
            continue;
        }

        // An invalid extension already has a more precise diagnostic and quick fix.
        if (!iequal_ascii(function.extension, ".sqf") && !iequal_ascii(function.extension, ".fsm"))
            continue;

        m_diagnostics.push_back({
                .file_fk = declaration_file_id,
                .source_file_fk = source_file_id,
                .line = lsp_line(function.declaration.line),
                .column = function.declaration.column,
                .offset = function.declaration.offset,
                .length = function.declaration.length,
                .severity = t_diagnostic::warning,
                .message = "CfgFunctions script '" + function.script_path + "' could not be resolved.",
                .content = function.qualified_name,
                .code = "CFGF-001",
        });

        const auto candidate = arma::local_mission_script_path(catalog, function);
        std::error_code parent_status_error;
        if (!candidate.has_value()
            || !path_equal(function.declaration.path, file_of(a).path)
            || !std::filesystem::is_directory(candidate->parent_path(), parent_status_error)
            || parent_status_error)
            continue;

        // Lexical confinement blocks `..`; canonical confinement also blocks an
        // existing directory symlink below the mission that points outside it.
        std::error_code root_canonical_error;
        std::error_code candidate_canonical_error;
        const auto canonical_root = std::filesystem::weakly_canonical(
                catalog.source_path.parent_path(), root_canonical_error);
        const auto canonical_candidate = std::filesystem::weakly_canonical(
                *candidate, candidate_canonical_error);
        if (root_canonical_error
            || candidate_canonical_error
            || !path_is_same_or_descendant_of(canonical_candidate, canonical_root))
            continue;

        code_action_tuple action{};
        action.code_action.kind = t_code_action::quick_fix;
        action.code_action.identifier = "CFGF-001";
        action.code_action.text = "Create CfgFunctions script '" + candidate->filename().string() + "'";
        action.changes.push_back({
                .operation = t_code_action_change::file_create,
                .path = candidate->string(),
                // File operations normally have no range, but the current LSP action
                // store uses these fields to associate an action with a diagnostic.
                .start_line = lsp_line(function.declaration.line),
                .start_column = function.declaration.column,
                .end_line = lsp_line(function.declaration.line),
                .end_column = function.declaration.column + function.declaration.length,
                .content = std::string{"/*\n"
                                       "    Function: "} + function.qualified_name
                           + "\n*/\n\nparams [];\n",
        });
        m_code_actions.push_back(std::move(action));
    }
}

void sqfvm::language_server::analysis::config_ast::visitors::general_visitor::analyze(
        sqfvm::language_server::analysis::config_ast::config_ast_analyzer &,
        const sqfvm::language_server::database::context &) {
}
