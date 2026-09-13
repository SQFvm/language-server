# CMakeList.txt : CMake project for sqf-vm-language-server, include source and define
# project specific logic here.
#
cmake_minimum_required(VERSION 3.16)

# Keep strict diagnostics scoped to language-server-owned translation units.
# Runtime and third-party targets retain their own warning policies, and warnings
# intentionally remain non-fatal while the existing codebase is being tightened.
function(sqfvm_enable_language_server_warnings target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE
                /W4
                /external:anglebrackets
                /external:W0
        )
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
        target_compile_options(${target_name} PRIVATE
                -Wall
                -Wextra
                -Wpedantic
        )
    endif()
endfunction()

# Add source to this project's executable.
add_executable(sqfvm_language_server
        lsp/jsonrpc.hpp
        lsp/lspserver.hpp
        lsp/data/file_events.hpp
        language_server.hpp
        language_server.logic.cpp
        language_server.lsp.cpp
        main.cpp
        main.hpp
        uri.hpp
        git_sha1.h
        analysis/sqf_ast/ast_visitor.hpp
        analysis/sqf_ast/sqf_ast_analyzer.cpp
        analysis/sqf_ast/sqf_ast_analyzer.hpp
        analysis/sqf_ast/visitors/general_visitor.hpp
        analysis/analyzer.hpp
        database/tables/t_diagnostic.h
        database/tables/t_file.h
        database/tables/t_file_history.h
        database/tables/t_reference.h
        database/tables/t_variable.h
        database/context.hpp
        database/orm_mappings.hpp
        util.hpp
        analysis/sqf_ast/visitors/general_visitor.cpp
        sqfvm_factory.cpp
        sqfvm_factory.hpp
        runtime_logger.hpp
        analysis/slspp_context.cpp
        analysis/slspp_context.hpp
        analysis/config_ast/config_ast_analyzer.cpp
        analysis/config_ast/config_ast_analyzer.hpp
        database/context.cpp
        analysis/sqf_ast/visitors/scripted_visitor.cpp
        analysis/sqf_ast/visitors/scripted_visitor.hpp
        lsp/server.cpp
        lsp/server.hpp
        lsp/data/enums.hpp
        analysis/sqfvm_analyzer.hpp
        analysis/sqfvm_analyzer.cpp
        analysis/file_analyzer.hpp
        analysis/db_analyzer.hpp
        lsp/lspserver.cpp
        database/tables/t_file_include.h
        analysis/config_ast/visitors/general_visitor.cpp
        arma/cfg_functions.hpp
)

set_target_properties(sqfvm_language_server PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
)
sqfvm_enable_language_server_warnings(sqfvm_language_server)

# Add local git revision header
list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake/")
include(GetGitRevisionDescription)
get_git_head_revision(GIT_REFSPEC GIT_SHA1)
configure_file("${PROJECT_SOURCE_DIR}/cmake/git_sha1.cpp.in" "${CMAKE_CURRENT_BINARY_DIR}/git_sha1.cpp" @ONLY)
target_sources(sqfvm_language_server PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/git_sha1.cpp")

# Find packages (use vcpkg to setup packages and pass -DCMAKE_TOOLCHAIN_FILE=[...]\vcpkg\scripts\buildsystems\vcpkg.cmake into cmake)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(unofficial-sqlite3 CONFIG REQUIRED)
find_package(SqliteOrm CONFIG REQUIRED)

if(CMAKE_COMPILER_IS_GNUCC)
    find_package(date CONFIG REQUIRED)
    target_link_libraries(sqfvm_language_server PRIVATE date::date date::date-tz)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fpermissive")
endif()

target_link_libraries(sqfvm_language_server PRIVATE slibsqfvm sqfvm_arma_config)
target_link_libraries(sqfvm_language_server PRIVATE nlohmann_json::nlohmann_json)
target_link_libraries(sqfvm_language_server PRIVATE unofficial::sqlite3::sqlite3)
target_link_libraries(sqfvm_language_server PRIVATE sqlite_orm::sqlite_orm)

if(BUILD_TESTING)
    add_executable(sqfvm_jsonrpc_tests
            tests/jsonrpc_tests.cpp
            lsp/server.cpp
            lsp/lspserver.cpp
    )
    set_target_properties(sqfvm_jsonrpc_tests PROPERTIES
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
            CXX_EXTENSIONS OFF
    )
    sqfvm_enable_language_server_warnings(sqfvm_jsonrpc_tests)
    target_link_libraries(sqfvm_jsonrpc_tests PRIVATE nlohmann_json::nlohmann_json)
    add_test(NAME sqfvm_jsonrpc_tests COMMAND sqfvm_jsonrpc_tests)

    add_executable(sqfvm_cfg_functions_tests
            tests/cfg_functions_tests.cpp
            arma/cfg_functions.hpp
    )
    set_target_properties(sqfvm_cfg_functions_tests PROPERTIES
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
            CXX_EXTENSIONS OFF
    )
    target_link_libraries(sqfvm_cfg_functions_tests PRIVATE sqfvm_arma_config)
    add_test(NAME sqfvm_cfg_functions_tests COMMAND sqfvm_cfg_functions_tests)

    add_executable(sqfvm_database_case_tests
            tests/database_case_tests.cpp
            database/context.cpp
    )
    set_target_properties(sqfvm_database_case_tests PROPERTIES
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
            CXX_EXTENSIONS OFF
    )
    sqfvm_enable_language_server_warnings(sqfvm_database_case_tests)
    target_link_libraries(sqfvm_database_case_tests PRIVATE
            nlohmann_json::nlohmann_json
            unofficial::sqlite3::sqlite3
            sqlite_orm::sqlite_orm
            slibsqfvm
    )
    add_test(NAME sqfvm_database_case_tests COMMAND sqfvm_database_case_tests)

    add_executable(sqfvm_util_tests
            tests/util_tests.cpp
    )
    set_target_properties(sqfvm_util_tests PROPERTIES
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
            CXX_EXTENSIONS OFF
    )
    sqfvm_enable_language_server_warnings(sqfvm_util_tests)
    target_link_libraries(sqfvm_util_tests PRIVATE
            nlohmann_json::nlohmann_json
            unofficial::sqlite3::sqlite3
            sqlite_orm::sqlite_orm
            slibsqfvm
    )
    add_test(NAME sqfvm_util_tests COMMAND sqfvm_util_tests)
endif()
