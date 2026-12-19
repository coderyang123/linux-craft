cmake_minimum_required(VERSION 3.25)

if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(lab02_craft_utils LANGUAGES C)

    set(CMAKE_C_STANDARD 23)
    set(CMAKE_C_STANDARD_REQUIRED ON)
    set(CMAKE_C_EXTENSIONS OFF)
    set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
    add_compile_definitions(_GNU_SOURCE)
    add_compile_options(-g)

    option(CRAFT_ENABLE_ASAN "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
    option(CRAFT_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
    option(CRAFT_WERROR "Treat compiler warnings as errors" OFF)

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

    include(CTest)
endif ()

find_package(Threads REQUIRED)

add_library(craft_utils STATIC
        src/err.c
        src/str.c
        src/vec.c
        src/log.c
        src/cli.c
)

target_include_directories(craft_utils
        PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(craft_utils
        PRIVATE
        Threads::Threads
)

set_target_properties(craft_utils PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)

target_compile_options(craft_utils
        PRIVATE
        -Wall
        -Wextra
        -Wpedantic
)

add_executable(test_craft_utils
        tests/test_utils.c
)

target_link_libraries(test_craft_utils
        PRIVATE
        craft_utils
        Threads::Threads
)

set_target_properties(test_craft_utils PROPERTIES
        C_STANDARD 23
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
)

target_compile_options(test_craft_utils
        PRIVATE
        -Wall
        -Wextra
        -Wpedantic
)

add_test(NAME lab02_m1_err COMMAND test_craft_utils err)
add_test(NAME lab02_m2_str COMMAND test_craft_utils str)
add_test(NAME lab02_m3_vec COMMAND test_craft_utils vec)
add_test(NAME lab02_m4_log COMMAND test_craft_utils log)
add_test(NAME lab02_m5_cli COMMAND test_craft_utils cli)
add_test(NAME lab02_craft_utils_test COMMAND test_craft_utils all)
