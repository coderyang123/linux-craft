if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.25)
    project(lab05_threadpool LANGUAGES C)

    set(CMAKE_C_STANDARD 23)
    set(CMAKE_C_STANDARD_REQUIRED ON)
    set(CMAKE_C_EXTENSIONS OFF)

    add_compile_options(-Wall -Wextra -pedantic -g)
    enable_testing()
endif ()

find_package(Threads REQUIRED)

add_library(craft_threadpool STATIC
        src/deque.c
        src/threadpool.c
)

target_include_directories(craft_threadpool PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(craft_threadpool PUBLIC
        Threads::Threads
)

add_executable(test_threadpool
        tests/test_threadpool.c
)

target_link_libraries(test_threadpool PRIVATE
        craft_threadpool
)

add_test(NAME lab05_threadpool_test COMMAND test_threadpool)
