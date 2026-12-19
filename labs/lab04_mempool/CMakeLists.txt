cmake_minimum_required(VERSION 3.25)

if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(lab04_mempool LANGUAGES C)
    set(CMAKE_C_STANDARD 23)
    set(CMAKE_C_STANDARD_REQUIRED ON)
    set(CMAKE_C_EXTENSIONS OFF)
    add_compile_definitions(_GNU_SOURCE)
    add_compile_options(-Wall -Wextra -pedantic -g)
    option(CRAFT_BENCHMARKS "Build and register benchmark runs separately from unit tests" OFF)
    enable_testing()
endif ()

add_library(craft_mempool STATIC
        src/mempool.c
)

target_include_directories(craft_mempool PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_definitions(craft_mempool PUBLIC _GNU_SOURCE)
set_target_properties(craft_mempool PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)
target_compile_options(craft_mempool PRIVATE -Wall -Wextra -pedantic)

add_executable(test_mempool
        tests/test_mempool.c
)

target_link_libraries(test_mempool PRIVATE craft_mempool)
target_compile_definitions(test_mempool PRIVATE _GNU_SOURCE)
set_target_properties(test_mempool PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)
target_compile_options(test_mempool PRIVATE -Wall -Wextra -pedantic)

add_test(NAME lab04_mempool_test COMMAND test_mempool)
if (CRAFT_BENCHMARKS)
    add_test(NAME lab04_mempool_bench COMMAND test_mempool --bench)
endif ()
