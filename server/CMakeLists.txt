# CMakeList.txt : Top-level CMake project file, do global configuration
# and include sub-projects here.
cmake_minimum_required(VERSION 3.16)
project(sqfvm_language_server)
include(CTest)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Compile with bigobj flag on clang, gcc, and msvc with the correct flags
# if (CMAKE_CXX_COMPILER_ID STREQUAL "Clang" OR CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
#     set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wa,-mbig-obj")
# elseif (CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
#     set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /bigobj")
# endif ()


# Add SQF-VM
set(SQFVM_ENABLE_SQC_SUPPORT TRUE)
add_subdirectory("${PROJECT_SOURCE_DIR}/extern/runtime")

# Arma-specific project model shared by the language server and debug adapter.
# Keeping it independent avoids coupling either protocol executable to the other.
add_library(sqfvm_arma_config STATIC
        sqfvm_language_server/arma/cfg_functions.cpp
        sqfvm_language_server/arma/cfg_functions.hpp
)
set_target_properties(sqfvm_arma_config PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
)
target_include_directories(sqfvm_arma_config PUBLIC "${PROJECT_SOURCE_DIR}")
target_link_libraries(sqfvm_arma_config PUBLIC slibsqfvm)

# Include sub-projects.
add_subdirectory(sqfvm_language_server)
add_subdirectory(sqfvm_debug_adapter)
