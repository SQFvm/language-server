#include "../arma/cfg_functions.hpp"

#include <runtime/logging.h>

#include <algorithm>
#include <cstdlib>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace {
    class test_logger final : public Logger {
    public:
        void log(const LogMessageBase &message) override {
            last_message = message.formatMessage();
            ++message_count;
        }

        std::string last_message;
        std::size_t message_count{};
    };

    [[noreturn]] void fail(const std::string &message) {
        std::cerr << message << '\n';
        std::exit(1);
    }

    void require(bool condition, const std::string &message) {
        if (!condition)
            fail(message);
    }

    void mission_defaults_are_resolved() {
        test_logger logger;
        auto catalog = sqfvm::language_server::arma::parse_cfg_functions(
                logger,
                R"(
class CfgFunctions {
    class TAG {
        class Category {
            class functionName {};
        };
    };
};
)",
                "C:/mission/description.ext",
                sqfvm::language_server::arma::config_source_kind::mission);
        require(catalog.has_value(), "mission CfgFunctions did not parse: " + logger.last_message);
        require(catalog->issues.empty(), "mission defaults unexpectedly produced an issue");
        require(catalog->functions.size() == 1, "mission function was not discovered");
        const auto &function = catalog->functions.front();
        require(function.qualified_name == "TAG_fnc_functionName", "qualified function name is wrong");
        require(function.script_path == "Functions/Category/fn_functionName.sqf", "mission default path is wrong");
        require(function.extension == ".sqf", "mission default extension is wrong");
        require(sqfvm::language_server::arma::local_mission_script_path(*catalog, function)
                == std::optional<std::filesystem::path>{"C:/mission/Functions/Category/fn_functionName.sqf"},
                "mission path was not mapped below the Description.ext root");
    }

    void overrides_are_order_independent() {
        test_logger logger;
        auto catalog = sqfvm::language_server::arma::parse_cfg_functions(
                logger,
                R"(
class CfgFunctions {
    class LongProjectName {
        class Category {
            class directFile { file = "special/direct.sqf"; };
            class stateMachine { ext = ".fsm"; };
            file = "project/functions";
        };
        tag = "PRJ";
    };
};
)",
                "C:/addon/config.cpp",
                sqfvm::language_server::arma::config_source_kind::addon);
        require(catalog.has_value(), "override CfgFunctions did not parse: " + logger.last_message);
        require(catalog->issues.empty(), "valid addon overrides unexpectedly produced an issue");
        require(catalog->functions.size() == 2, "override functions were not discovered");
        require(catalog->functions[0].qualified_name == "PRJ_fnc_directFile", "tag override was ignored");
        require(catalog->functions[0].script_path == "special/direct.sqf", "function file must replace category path");
        require(catalog->functions[1].script_path == "project/functions/fn_stateMachine.fsm",
                "category file or FSM extension was ignored");
        require(!sqfvm::language_server::arma::local_mission_script_path(*catalog, catalog->functions[0]).has_value(),
                "addon path must remain logical until an Arma virtual mapping resolves it");
    }

    void addon_requirements_and_extensions_are_checked() {
        test_logger logger;
        auto catalog = sqfvm::language_server::arma::parse_cfg_functions(
                logger,
                R"(
class CfgFunctions {
    class TAG {
        class Category {
            class broken { ext = ".txt"; };
        };
    };
};
)",
                "C:/addon/config.cpp",
                sqfvm::language_server::arma::config_source_kind::addon);
        require(catalog.has_value(), "invalid addon CfgFunctions did not parse: " + logger.last_message);
        require(catalog->functions.size() == 1, "invalid addon function was not discovered");
        require(catalog->issues.size() == 2, "expected missing-file and invalid-extension issues");
        require(catalog->issues[0].kind
                == sqfvm::language_server::arma::cfg_functions_issue_kind::addon_category_file_required,
                "missing addon category file issue was not emitted");
        require(catalog->issues[1].kind
                == sqfvm::language_server::arma::cfg_functions_issue_kind::unsupported_extension,
                "invalid extension issue was not emitted");
        require(catalog->issues[1].replacement == std::optional<std::string>{"\".sqf\""},
                "invalid extension does not offer the safe SQF replacement");
    }

    void extension_checks_are_case_insensitive() {
        test_logger logger;
        auto catalog = sqfvm::language_server::arma::parse_cfg_functions(
                logger,
                R"(
class CfgFunctions {
    class TAG {
        class Category {
            class upperCase { ext = ".SQF"; };
        };
    };
};
)",
                "C:/mission/description.ext",
                sqfvm::language_server::arma::config_source_kind::mission);
        require(catalog.has_value(), "uppercase extension config did not parse: " + logger.last_message);
        require(catalog->issues.empty(), "uppercase .SQF extension must be accepted");
        require(catalog->functions.front().script_path == "Functions/Category/fn_upperCase.SQF",
                "uppercase extension was not preserved in the logical path");
    }

    void invalid_header_types_have_a_safe_default_fix() {
        using namespace sqfvm::language_server::arma;
        test_logger logger;
        auto catalog = parse_cfg_functions(
                logger,
                R"(
class CfgFunctions {
    class TAG {
        class Category {
            class broken { headerType = 2; };
        };
    };
};
)",
                "C:/mission/description.ext",
                config_source_kind::mission);
        require(catalog.has_value(), "invalid headerType config did not parse: " + logger.last_message);
        require(catalog->issues.size() == 1
                && catalog->issues.front().kind == cfg_functions_issue_kind::invalid_header_type,
                "invalid headerType did not produce its dedicated issue");
        require(catalog->issues.front().replacement == std::optional<std::string>{"0"},
                "invalid headerType does not offer the safe default replacement");
        require(!catalog->functions.front().header_type.has_value(),
                "invalid headerType leaked into project metadata");
    }

    void mission_quick_fix_paths_cannot_escape_the_mission() {
        using namespace sqfvm::language_server::arma;
        cfg_functions_catalog catalog{
                .source_kind = config_source_kind::mission,
                .source_path = "C:/mission/description.ext",
        };
        cfg_function function{};

        function.script_path = "../outside.sqf";
        require(!local_mission_script_path(catalog, function).has_value(),
                "parent traversal escaped the mission root");
        function.script_path = "/rooted/outside.sqf";
        require(!local_mission_script_path(catalog, function).has_value(),
                "rooted path was treated as a local quick-fix target");
        function.script_path = "C:/outside.sqf";
        require(!local_mission_script_path(catalog, function).has_value(),
                "drive-rooted path was treated as a local quick-fix target");
        function.script_path = "Functions/../safe.sqf";
        require(local_mission_script_path(catalog, function)
                == std::optional<std::filesystem::path>{"C:/mission/safe.sqf"},
                "normalized path inside the mission root should remain valid");

        catalog.source_path = "description.ext";
        function.script_path = "../outside.sqf";
        require(!local_mission_script_path(catalog, function).has_value(),
                "parent traversal escaped a relative Description.ext root");
        function.script_path = "Functions/../safe.sqf";
        require(local_mission_script_path(catalog, function)
                == std::optional<std::filesystem::path>{"safe.sqf"},
                "safe normalization below a relative Description.ext root was rejected");
    }

    void nested_cfg_functions_is_not_the_global_registry() {
        test_logger logger;
        auto catalog = sqfvm::language_server::arma::parse_cfg_functions(
                logger,
                R"(
class Wrapper {
    class CfgFunctions {
        class TAG {
            class Category {
                class mustNotBeIndexed {};
            };
        };
    };
};
)",
                "C:/mission/description.ext",
                sqfvm::language_server::arma::config_source_kind::mission);
        require(catalog.has_value(), "nested-class config did not parse: " + logger.last_message);
        require(catalog->functions.empty(), "nested CfgFunctions was incorrectly indexed as the root registry");
    }

    void inheritance_and_project_metadata_are_resolved() {
        using namespace sqfvm::language_server::arma;
        test_logger logger;
        auto catalog = parse_cfg_functions(
                logger,
                R"(
class CfgPatches {
    class BasePatch {
        requiredVersion = 2.14;
        requiredAddons[] = {"A3_Data_F"};
        units[] = {"TAG_Unit"};
    };
    class ChildPatch : BasePatch {
        addonRootClass = "BasePatch";
        requiredAddons[] += {"CBA_Main"};
        weapons[] = {"TAG_Weapon"};
        skipWhenMissingDependencies = 1;
    };
};
class CfgFunctions {
    class BaseTag {
        tag = "BASE";
        class BaseCategory {
            file = "x/project/base";
            requiredAddons[] = {"A3_Data_F"};
            class inherited {
                preInit = 1;
                headerType = -1;
            };
        };
    };
    class ProjectTag : BaseTag {
        tag = "TAG";
        class DerivedCategory : BaseCategory {
            file = "x/project/derived";
            requiredAddons[] += {"CBA_Main"};
            class inherited : inherited {
                postInit = 1;
                preStart = 1;
                recompile = 1;
            };
        };
    };
};
)",
                "C:/addon/config.cpp",
                config_source_kind::addon);
        require(catalog.has_value(), "inherited project config did not parse: " + logger.last_message);

        const auto function = std::find_if(catalog->functions.begin(), catalog->functions.end(), [](const auto &entry) {
            return entry.qualified_name == "TAG_fnc_inherited";
        });
        require(function != catalog->functions.end(), "derived CfgFunctions entry was not discovered");
        require(function->script_path == "x/project/derived/fn_inherited.sqf",
                "derived category file did not override its inherited path");
        require(function->required_addons == std::vector<std::string>({"A3_Data_F", "CBA_Main"}),
                "inherited and appended category dependencies were not combined");
        require(function->pre_init && function->post_init && function->pre_start && function->recompile,
                "lifecycle metadata was not inherited and overlaid");
        require(function->header_type == std::optional<int>{-1}, "headerType metadata was not inherited");

        const auto patch = std::find_if(catalog->patches.begin(), catalog->patches.end(), [](const auto &entry) {
            return entry.name == "ChildPatch";
        });
        require(patch != catalog->patches.end(), "derived CfgPatches entry was not discovered");
        require(patch->required_version == std::optional<double>{2.14},
                "requiredVersion was not inherited");
        require(patch->required_addons == std::vector<std::string>({"A3_Data_F", "CBA_Main"}),
                "CfgPatches requiredAddons inheritance/append was lost");
        require(patch->units == std::vector<std::string>({"TAG_Unit"})
                && patch->weapons == std::vector<std::string>({"TAG_Weapon"}),
                "CfgPatches content metadata was not preserved");
        require(patch->addon_root_class == std::optional<std::string>{"BasePatch"}
                && patch->skip_when_missing_dependencies,
                "CfgPatches root/skip metadata was not preserved");
    }

    void pbo_virtual_root_is_discovered_within_the_project_boundary() {
        using namespace sqfvm::language_server::arma;
        const auto root = std::filesystem::temp_directory_path()
                          / ("sqfvm-cfg-pbo-"
                             + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        const auto addon = root / "addons" / "test_addon";
        const auto config = addon / "config" / "config.cpp";
        std::filesystem::create_directories(config.parent_path());
        std::ofstream(addon / "$PBOPREFIX$.txt", std::ios::binary) << "x\\project\\addons\\test_addon\r\n";
        std::ofstream(config, std::ios::binary) << "class CfgFunctions {};";

        const auto mapping = find_pbo_virtual_mapping(config, root);
        require(mapping.has_value(), "PBO prefix marker above config.cpp was not found");
        require(mapping->physical_root.lexically_normal() == addon.lexically_normal(),
                "PBO mapping used the marker file instead of its addon root");
        require(mapping->virtual_root == "x/project/addons/test_addon",
                "PBO virtual namespace was not normalized");

        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
    }

    void invalid_config_is_rejected_by_the_shared_parser() {
        test_logger logger;
        auto catalog = sqfvm::language_server::arma::parse_cfg_functions(
                logger,
                "class CfgFunctions {",
                "C:/mission/description.ext",
                sqfvm::language_server::arma::config_source_kind::mission);
        require(!catalog.has_value(), "invalid config unexpectedly produced a CfgFunctions catalog");
        require(logger.message_count > 0, "invalid config did not report a parser diagnostic");
    }
}

int main() {
    mission_defaults_are_resolved();
    overrides_are_order_independent();
    addon_requirements_and_extensions_are_checked();
    extension_checks_are_case_insensitive();
    invalid_header_types_have_a_safe_default_fix();
    mission_quick_fix_paths_cannot_escape_the_mission();
    nested_cfg_functions_is_not_the_global_registry();
    inheritance_and_project_metadata_are_resolved();
    pbo_virtual_root_is_discovered_within_the_project_boundary();
    invalid_config_is_rejected_by_the_shared_parser();
    return 0;
}
