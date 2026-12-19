cmake_minimum_required(VERSION 3.25)

if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(lab07_reactor_http LANGUAGES C)

    set(CMAKE_C_STANDARD 23)
    set(CMAKE_C_STANDARD_REQUIRED ON)
    set(CMAKE_C_EXTENSIONS OFF)

    add_compile_options(-g)
    enable_testing()
endif ()

find_package(Threads REQUIRED)

add_library(craft_reactor_http STATIC
        src/buffer.c
        src/event_loop.c
        src/http_parser.c
        src/http_server.c
)
set_target_properties(craft_reactor_http PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)
target_include_directories(craft_reactor_http
        PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_definitions(craft_reactor_http PUBLIC _GNU_SOURCE)
target_compile_features(craft_reactor_http PUBLIC c_std_23)
target_compile_options(craft_reactor_http PRIVATE -Wall -Wextra -pedantic)

add_executable(reactor_http_server src/main.c)
set_target_properties(reactor_http_server PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)
target_link_libraries(reactor_http_server PRIVATE craft_reactor_http)
target_compile_options(reactor_http_server PRIVATE -Wall -Wextra -pedantic)

add_executable(test_http_parser tests/test_http_parser.c)
set_target_properties(test_http_parser PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)
target_link_libraries(test_http_parser PRIVATE craft_reactor_http)
target_compile_options(test_http_parser PRIVATE -Wall -Wextra -pedantic)

add_executable(test_http_server tests/test_http_server.c)
set_target_properties(test_http_server PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)
target_link_libraries(test_http_server PRIVATE craft_reactor_http Threads::Threads)
target_compile_options(test_http_server PRIVATE -Wall -Wextra -pedantic)

add_test(NAME lab07_http_parser_test COMMAND test_http_parser)
add_test(NAME lab07_http_server_test COMMAND test_http_server)
