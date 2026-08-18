#ifndef SQFVM_LANGUAGE_SERVER_ANALYSIS_SQF_AST_VISITORS_VARIABLES_VISITOR_HPP
#define SQFVM_LANGUAGE_SERVER_ANALYSIS_SQF_AST_VISITORS_VARIABLES_VISITOR_HPP

#include "../ast_visitor.hpp"
#include "../../../database/tables/t_reference.h"
#include "../../../database/tables/t_variable.h"
#include <vector>
#include <string>
#include <string_view>
#include <numeric>
#include <optional>
#include <stack>

namespace sqfvm::language_server::analysis::sqf_ast::visitors {
    class general_visitor : public ast_visitor {
        struct scope {
            // The amount of children this scope has
            size_t child_count;

            // The scope's name used to identify a variable during visitation
            std::string full_name;

            // Whether this scope is detached from the parent scope, aborting further lookup for variables
            // once this scope is reached
            bool is_detached;
        };

        std::stack<std::string> m_namespace_stack;
        std::vector<scope> m_scope_stack;
        std::stack<database::tables::t_reference> m_method_temporary_stack;
        std::optional<database::tables::t_reference> m_assignment_candidate;

        [[nodiscard]] bool is_left_side_of_assignment(
                const std::vector<const ::sqf::parser::sqf::bison::astnode *> &parent_nodes,
                const ::sqf::parser::sqf::bison::astnode &node) const;

        [[nodiscard]] bool is_right_side_of_assignment(
                const std::vector<const ::sqf::parser::sqf::bison::astnode *> &parent_nodes,
                const ::sqf::parser::sqf::bison::astnode &node) const;

        [[nodiscard]] database::tables::t_reference make_reference(
                sqf_ast_analyzer &a,
                const ::sqf::parser::sqf::bison::astnode &node);

        [[nodiscard]] database::tables::t_reference make_reference(
                sqfvm::language_server::analysis::sqf_ast::sqf_ast_analyzer &a,
                const sqf::parser::sqf::bison::astnode &node,
                const database::tables::t_variable &variable,
                const database::tables::t_reference::access_flags &access);

        [[nodiscard]] database::tables::t_variable get_or_create_variable(
                sqf_ast_analyzer &a,
                std::string_view name,
                bool is_declaration = false);

        std::string push_scope(
                sqf_ast_analyzer &a,
                const ::sqf::parser::sqf::bison::astnode &node,
                const std::vector<const ::sqf::parser::sqf::bison::astnode *> &parent_nodes);

        void pop_scope();

        void push_namespace(std::string name) {
            m_namespace_stack.push(std::move(name));
        }

        void pop_namespace() {
            m_namespace_stack.pop();
        }

        [[nodiscard]] std::string get_namespace() const {
            if (m_namespace_stack.empty()) {
                return "missionNamespace";
            }
            return m_namespace_stack.top();
        }

        void expression_handle_needless_parentheses(
                sqfvm::language_server::analysis::sqf_ast::sqf_ast_analyzer &a,
                const sqf::parser::sqf::bison::astnode &node,
                const std::vector<const ::sqf::parser::sqf::bison::astnode *> &parent_nodes);

        void expression_handling_of_private(
                sqf_ast_analyzer &a,
                const sqf::parser::sqf::bison::astnode &node);

        void expression_handling_of_params(
                sqf_ast_analyzer &a,
                const sqf::parser::sqf::bison::astnode &node);

        void expression_handling_of_getvariable(
                sqfvm::language_server::analysis::sqf_ast::sqf_ast_analyzer &a,
                const sqf::parser::sqf::bison::astnode &node);

        void expression_handling_of_setvariable(
                sqfvm::language_server::analysis::sqf_ast::sqf_ast_analyzer &a,
                const sqf::parser::sqf::bison::astnode &node);

        static bool node_is_expression(const sqf::parser::sqf::bison::astnode &parent);

        [[nodiscard]] bool
        is_detached_scope(const std::vector<const ::sqf::parser::sqf::bison::astnode *> &parent_nodes) const;

        void expression_handling_of_isnil(sqf_ast_analyzer &a, const sqf::parser::sqf::bison::astnode &node);

        void add_magic_variables_to_current_scope(
                sqf_ast_analyzer &a,
                const ::sqf::parser::sqf::bison::astnode &node,
                const std::vector<const ::sqf::parser::sqf::bison::astnode *> &parent_nodes);

        void add_variable_case_quick_fix(
                sqf_ast_analyzer &a,
                const database::tables::t_variable &variable,
                const database::tables::t_reference &reference,
                std::string_view reference_content);

        uint64_t file_id_of(
                sqf_ast_analyzer &a,
                const sqf::parser::sqf::bison::astnode &node);

    public:
        ~general_visitor() override = default;

        void start(sqf_ast_analyzer &a) override;


        void enter(
                sqf_ast_analyzer &a,
                const ::sqf::parser::sqf::bison::astnode &node,
                const std::vector<const ::sqf::parser::sqf::bison::astnode *> &parent_nodes
        ) override;

        void exit(
                sqf_ast_analyzer &a,
                const ::sqf::parser::sqf::bison::astnode &node,
                const std::vector<const ::sqf::parser::sqf::bison::astnode *> &parent_nodes) override;

        void end(
                sqf_ast_analyzer &a) override;

        void analyze(
                sqfvm::language_server::analysis::sqf_ast::sqf_ast_analyzer &sqf_ast_analyzer,
                database::context &context) override;
    };
}
#endif // SQFVM_LANGUAGE_SERVER_ANALYSIS_SQF_AST_VISITORS_VARIABLES_VISITOR_HPP
