cmake_minimum_required(VERSION 3.25)

# Stage 8 Lab: Production Daemon Framework & Performance Tuning Arena (C23)
if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(lab08_daemon_perf LANGUAGES C)

    set(CMAKE_C_STANDARD 23)
    set(CMAKE_C_STANDARD_REQUIRED ON)
    set(CMAKE_C_EXTENSIONS OFF)

    add_compile_options(-g)
    enable_testing()
endif ()

find_package(Threads REQUIRED)

# Reusable C23 production daemon static library
add_library(craft_daemon STATIC
        src/daemon.c
)
set_target_properties(craft_daemon PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)
target_include_directories(craft_daemon
        PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_definitions(craft_daemon PUBLIC _GNU_SOURCE)
target_compile_features(craft_daemon PUBLIC c_std_23)
target_compile_options(craft_daemon PRIVATE -Wall -Wextra -pedantic)

# Example daemon binary demonstrating PID lock, SIGHUP reload, and SIGTERM shutdown
add_executable(craft_daemon_demo
        src/daemon_demo.c
)
set_target_properties(craft_daemon_demo PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)
target_link_libraries(craft_daemon_demo
        PRIVATE
        craft_daemon
)
target_compile_options(craft_daemon_demo PRIVATE -Wall -Wextra -pedantic)

# Interactive performance tuning arena compiled with frame pointers for crisp perf stacks
add_executable(perf_arena
        src/perf_target.c
)
set_target_properties(perf_arena PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)
target_compile_definitions(perf_arena PRIVATE _GNU_SOURCE)
target_link_libraries(perf_arena
        PRIVATE
        Threads::Threads
)
target_compile_options(perf_arena
        PRIVATE
        -Wall -Wextra -pedantic -fno-omit-frame-pointer
)

# Unit tests for craft_daemon
add_executable(test_daemon
        tests/test_daemon.c
)
set_target_properties(test_daemon PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)
target_link_libraries(test_daemon
        PRIVATE
        craft_daemon
)
target_compile_options(test_daemon PRIVATE -Wall -Wextra -pedantic)
target_compile_definitions(test_daemon
        PRIVATE
        CRAFT_DAEMON_DEMO_PATH="$<TARGET_FILE:craft_daemon_demo>"
        CRAFT_PERF_ARENA_PATH="$<TARGET_FILE:perf_arena>"
)
add_dependencies(test_daemon craft_daemon_demo perf_arena)

add_test(NAME lab08_daemon_test COMMAND test_daemon)
