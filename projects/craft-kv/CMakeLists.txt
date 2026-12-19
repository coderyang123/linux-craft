cmake_minimum_required(VERSION 3.25)

if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(craft_kv LANGUAGES C)
    set(CMAKE_C_STANDARD 23)
    set(CMAKE_C_STANDARD_REQUIRED ON)
    set(CMAKE_C_EXTENSIONS OFF)
    add_compile_definitions(_GNU_SOURCE)
    add_compile_options(-Wall -Wextra -pedantic -g)
    enable_testing()
endif ()

add_library(craft_kv_engine STATIC
        src/kv_dict.c
        src/kv_wal.c
        src/kv_resp.c
        src/kv_server.c
)

target_compile_definitions(craft_kv_engine PUBLIC _GNU_SOURCE)

target_include_directories(craft_kv_engine
        PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

set_target_properties(craft_kv_engine PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)

target_compile_options(craft_kv_engine PRIVATE -Wall -Wextra -pedantic)

add_executable(craft-kv-server
        src/main.c
)
target_link_libraries(craft-kv-server PRIVATE craft_kv_engine)
set_target_properties(craft-kv-server PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)
target_compile_options(craft-kv-server PRIVATE -Wall -Wextra -pedantic)

add_executable(craft-kv-cli
        src/cli_main.c
)
target_link_libraries(craft-kv-cli PRIVATE craft_kv_engine)
set_target_properties(craft-kv-cli PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)
target_compile_options(craft-kv-cli PRIVATE -Wall -Wextra -pedantic)

add_executable(test_craft_kv
        tests/test_craft_kv.c
)
target_link_libraries(test_craft_kv PRIVATE craft_kv_engine)
set_target_properties(test_craft_kv PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)
target_compile_options(test_craft_kv PRIVATE -Wall -Wextra -pedantic)

add_test(NAME stage09_craft_kv_test COMMAND test_craft_kv)

add_executable(test_craft_kv_integration
        tests/test_craft_kv_integration.c
)
target_link_libraries(test_craft_kv_integration PRIVATE craft_kv_engine)
add_dependencies(test_craft_kv_integration craft-kv-cli)
set_target_properties(test_craft_kv_integration PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)
target_compile_options(test_craft_kv_integration PRIVATE -Wall -Wextra -pedantic)

add_test(
        NAME stage09_craft_kv_integration_test
        COMMAND test_craft_kv_integration $<TARGET_FILE:craft-kv-cli>
)
