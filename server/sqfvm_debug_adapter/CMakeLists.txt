find_package(nlohmann_json CONFIG REQUIRED)

add_library(sqfvm_debug_adapter_core STATIC
        debug_adapter.cpp
        debug_adapter.hpp
        dap_transport.hpp
)

set_target_properties(sqfvm_debug_adapter_core PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
)

target_link_libraries(sqfvm_debug_adapter_core PUBLIC
        slibsqfvm
        sqfvm_arma_config
        nlohmann_json::nlohmann_json
)

add_executable(sqfvm_debug_adapter main.cpp)
set_target_properties(sqfvm_debug_adapter PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
)
target_link_libraries(sqfvm_debug_adapter PRIVATE sqfvm_debug_adapter_core)

# Existing release packaging collects a flat language-server output directory.
# Co-locate the adapter so the same artifact layout contains both executables.
add_custom_command(TARGET sqfvm_debug_adapter POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:sqfvm_language_server>"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "$<TARGET_FILE:sqfvm_debug_adapter>"
                "$<TARGET_FILE_DIR:sqfvm_language_server>"
)

if(BUILD_TESTING)
    add_executable(sqfvm_dap_transport_tests tests/dap_transport_tests.cpp)
    set_target_properties(sqfvm_dap_transport_tests PROPERTIES
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
            CXX_EXTENSIONS OFF
    )
    target_link_libraries(sqfvm_dap_transport_tests PRIVATE nlohmann_json::nlohmann_json)
    add_test(NAME sqfvm_dap_transport_tests COMMAND sqfvm_dap_transport_tests)

    add_executable(sqfvm_debug_runtime_tests tests/debug_runtime_tests.cpp)
    set_target_properties(sqfvm_debug_runtime_tests PROPERTIES
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
            CXX_EXTENSIONS OFF
    )
    target_link_libraries(sqfvm_debug_runtime_tests PRIVATE slibsqfvm)
    add_test(NAME sqfvm_debug_runtime_tests COMMAND sqfvm_debug_runtime_tests)

    add_executable(sqfvm_debug_adapter_tests tests/debug_adapter_tests.cpp)
    set_target_properties(sqfvm_debug_adapter_tests PROPERTIES
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
            CXX_EXTENSIONS OFF
    )
    target_link_libraries(sqfvm_debug_adapter_tests PRIVATE sqfvm_debug_adapter_core)
    add_test(NAME sqfvm_debug_adapter_tests COMMAND sqfvm_debug_adapter_tests)
endif()
