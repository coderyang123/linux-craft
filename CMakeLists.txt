cmake_minimum_required(VERSION 3.25)
project(linux_craft LANGUAGES C)

# Modern C standard: Pure ISO C23 (ISO/IEC 9899:2024)
set(CMAKE_C_STANDARD 23)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Enable POSIX.1-2008 & Linux system extensions under strict -std=c23
add_compile_definitions(_GNU_SOURCE)

# Global strict compiler flags
add_compile_options(-Wall -Wextra -pedantic -g)

# Optional runtime sanitizer build presets, warning policy, & starter/solution switch
option(CRAFT_ENABLE_ASAN "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(CRAFT_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(CRAFT_USE_SOLUTIONS "Build reference solutions under solutions/ instead of starter labs where available" OFF)
option(CRAFT_WERROR "Treat compiler warnings as errors" OFF)
option(CRAFT_BENCHMARKS "Build and register benchmark runs separately from unit tests" OFF)

if (CRAFT_WERROR)
    add_compile_options(-Werror)
endif ()

if (CRAFT_ENABLE_ASAN AND CRAFT_ENABLE_TSAN)
    message(FATAL_ERROR "CRAFT_ENABLE_ASAN and CRAFT_ENABLE_TSAN cannot be enabled simultaneously.")
endif ()

if (CRAFT_ENABLE_ASAN)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
elseif (CRAFT_ENABLE_TSAN)
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
endif ()

# Unified output directories
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

enable_testing()

message(STATUS "Configuring Linux-Craft Curriculum Project (Pure Modern C23)...")
message(STATUS "Host System: ${CMAKE_SYSTEM_NAME} ${CMAKE_SYSTEM_VERSION}")
message(STATUS "C Compiler:  ${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}")

# Stages 2 - 8 Labs & Stage 9 Final Capstone
if (CRAFT_USE_SOLUTIONS)
    message(STATUS "Stage 02 mode: Reference Solution (solutions/lab02_craft_utils)")
    add_subdirectory(solutions/lab02_craft_utils)
else ()
    message(STATUS "Stage 02 mode: Student TDD Starter (labs/lab02_craft_utils)")
    add_subdirectory(labs/lab02_craft_utils)
endif ()
add_subdirectory(labs/lab03_myshell)
add_subdirectory(labs/lab04_mempool)
add_subdirectory(labs/lab05_threadpool)
add_subdirectory(labs/lab06_shm_logger)
add_subdirectory(labs/lab07_reactor_http)
add_subdirectory(labs/lab08_daemon_perf)
add_subdirectory(projects/craft-kv)
