cmake_minimum_required(VERSION 3.25)

if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(lab06_shm_logger LANGUAGES C)
    set(CMAKE_C_STANDARD 23)
    set(CMAKE_C_STANDARD_REQUIRED ON)
    set(CMAKE_C_EXTENSIONS OFF)
    add_compile_options(-g)
    include(CTest)
endif ()

find_package(Threads REQUIRED)

add_library(craft_shm_logger STATIC
        src/shm_ring.c
        src/logger_client.c
)

target_include_directories(craft_shm_logger
        PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_features(craft_shm_logger PUBLIC c_std_23)
target_compile_definitions(craft_shm_logger PUBLIC _GNU_SOURCE)
target_compile_options(craft_shm_logger PRIVATE -Wall -Wextra -pedantic)
target_link_libraries(craft_shm_logger
        PUBLIC
        Threads::Threads
        rt
)

add_executable(shm_logger_daemon
        src/logger_daemon.c
)

target_compile_options(shm_logger_daemon PRIVATE -Wall -Wextra -pedantic)
target_link_libraries(shm_logger_daemon
        PRIVATE
        craft_shm_logger
)

add_executable(test_shm_logger
        tests/test_shm_logger.c
)

target_compile_options(test_shm_logger PRIVATE -Wall -Wextra -pedantic)
target_link_libraries(test_shm_logger
        PRIVATE
        craft_shm_logger
)

add_executable(test_shm_daemon
        tests/test_shm_daemon.c
)

target_compile_options(test_shm_daemon PRIVATE -Wall -Wextra -pedantic)
target_compile_definitions(test_shm_daemon
        PRIVATE
        SHM_LOGGER_DAEMON_PATH="$<TARGET_FILE:shm_logger_daemon>"
)
target_link_libraries(test_shm_daemon
        PRIVATE
        craft_shm_logger
)
add_dependencies(test_shm_daemon shm_logger_daemon)

add_test(NAME lab06_shm_logger_test COMMAND test_shm_logger)
add_test(NAME lab06_shm_daemon_test COMMAND test_shm_daemon)
