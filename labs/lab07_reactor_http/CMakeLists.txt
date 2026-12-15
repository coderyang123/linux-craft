if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.25)
    project(lab07_reactor_http LANGUAGES C)

    set(CMAKE_C_STANDARD 23)
    set(CMAKE_C_STANDARD_REQUIRED ON)
    set(CMAKE_C_EXTENSIONS OFF)

    add_compile_options(-Wall -Wextra -pedantic -g)
    enable_testing()
endif ()

add_library(craft_reactor_http STATIC
        src/buffer.c
        src/event_loop.c
        src/http_parser.c
        src/http_server.c
)

target_include_directories(craft_reactor_http
        PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_features(craft_reactor_http PUBLIC c_std_23)

add_executable(reactor_http_server src/main.c)
target_link_libraries(reactor_http_server PRIVATE craft_reactor_http)

add_executable(test_http_parser tests/test_http_parser.c)
target_link_libraries(test_http_parser PRIVATE craft_reactor_http)

add_test(NAME lab07_http_parser_test COMMAND test_http_parser)
