# Stage 8 Lab: Production Daemon Framework & Performance Tuning Arena (C23)
if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.25)
    project(lab08_daemon_perf LANGUAGES C)

    set(CMAKE_C_STANDARD 23)
    set(CMAKE_C_STANDARD_REQUIRED ON)
    set(CMAKE_C_EXTENSIONS OFF)

    add_compile_options(-Wall -Wextra -pedantic -g)
endif ()

enable_testing()
find_package(Threads REQUIRED)

# Reusable C23 production daemon static library
add_library(craft_daemon STATIC
        src/daemon.c
)
target_include_directories(craft_daemon
        PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

# Example daemon binary demonstrating PID lock, SIGHUP reload, and SIGTERM shutdown
add_executable(craft_daemon_demo
        src/daemon_demo.c
)
target_link_libraries(craft_daemon_demo
        PRIVATE
        craft_daemon
)

# Interactive performance tuning arena compiled with frame pointers for crisp perf stacks
add_executable(perf_arena
        src/perf_target.c
)
target_link_libraries(perf_arena
        PRIVATE
        Threads::Threads
)
target_compile_options(perf_arena
        PRIVATE
        -fno-omit-frame-pointer
)

# Unit tests for craft_daemon
add_executable(test_daemon
        tests/test_daemon.c
)
target_link_libraries(test_daemon
        PRIVATE
        craft_daemon
)

add_test(NAME lab08_daemon_test COMMAND test_daemon)
