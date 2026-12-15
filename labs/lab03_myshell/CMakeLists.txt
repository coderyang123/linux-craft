if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.25)
    project(lab03_myshell LANGUAGES C)
    enable_testing()
endif ()

add_library(myshell_core STATIC
        src/parser.c
        src/jobs.c
        src/builtins.c
        src/exec.c
)

target_include_directories(myshell_core PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_definitions(myshell_core PUBLIC _GNU_SOURCE)

set_target_properties(myshell_core PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)

target_compile_options(myshell_core PRIVATE -Wall -Wextra -pedantic)

add_executable(myshell
        src/main.c
)

target_link_libraries(myshell PRIVATE myshell_core)

set_target_properties(myshell PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)

target_compile_options(myshell PRIVATE -Wall -Wextra -pedantic)

add_executable(test_myshell_parser
        tests/test_parser.c
)

target_link_libraries(test_myshell_parser PRIVATE myshell_core)

set_target_properties(test_myshell_parser PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)

target_compile_options(test_myshell_parser PRIVATE -Wall -Wextra -pedantic)

add_test(NAME lab03_myshell_parser_test COMMAND test_myshell_parser)
