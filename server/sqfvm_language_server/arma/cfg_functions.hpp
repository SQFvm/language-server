#ifndef SQFVM_LANGUAGE_SERVER_ARMA_CFG_FUNCTIONS_HPP
#define SQFVM_LANGUAGE_SERVER_ARMA_CFG_FUNCTIONS_HPP

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

class Logger;

namespace sqfvm::language_server::arma {

    enum class config_source_kind {
        mission,
        addon,
    };

    struct source_range {
        std::filesystem::path path;
        std::size_t line{};
        std::size_t column{};
        std::size_t offset{};
        std::size_t length{};
    };

    struct cfg_function {
        std::string qualified_name;
        std::string tag;
        std::string category;
        std::string name;
        std::string script_path;
        std::string extension;
        bool category_file_explicit{};
        bool function_file_explicit{};
        source_range declaration;
        std::optional<source_range> extension_value;
    };

    enum class cfg_functions_issue_kind {
        addon_category_file_required,
        unsupported_extension,
    };

    struct cfg_functions_issue {
        cfg_functions_issue_kind kind;
        source_range range;
        std::string message;
        std::optional<std::string> replacement;
    };

    struct cfg_functions_catalog {
        config_source_kind source_kind{config_source_kind::addon};
        std::filesystem::path source_path;
        std::vector<cfg_function> functions;
        std::vector<cfg_functions_issue> issues;
    };

    /**
     * Parses preprocessed Arma config text and extracts CfgFunctions declarations.
     *
     * The caller retains responsibility for preprocessing so that its include and
     * virtual-path mappings are used consistently. The parser honours #line markers
     * emitted by SQF-VM's preprocessor when reporting declaration source locations.
     */
    [[nodiscard]] std::optional<cfg_functions_catalog> parse_cfg_functions(
            Logger &logger,
            std::string preprocessed_text,
            const std::filesystem::path &source_path,
            config_source_kind source_kind);

    [[nodiscard]] config_source_kind config_source_kind_from_path(
            const std::filesystem::path &source_path);

    /**
     * Maps a mission CfgFunctions path to its local Description.ext root.
     * Addon paths are rooted in Arma's game filesystem and intentionally remain
     * unresolved here; callers must use an explicit virtual/PBO mapping for them.
     */
    [[nodiscard]] std::optional<std::filesystem::path> local_mission_script_path(
            const cfg_functions_catalog &catalog,
            const cfg_function &function);

}

#endif // SQFVM_LANGUAGE_SERVER_ARMA_CFG_FUNCTIONS_HPP
