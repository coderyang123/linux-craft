cmake_minimum_required(VERSION 3.25)
project(w05_cmake_playground LANGUAGES C)

set(CMAKE_C_STANDARD 23)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_library(greet STATIC
        src/greet.c
)

# 实验提示：试着把下面这行的 PUBLIC 改成 PRIVATE，重新编译看 app.c 会报什么错！
target_include_directories(greet
        PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_options(greet
        PRIVATE
        -Wall -Wextra -pedantic -g
)

add_executable(greet_app
        src/app.c
)

target_link_libraries(greet_app
        PRIVATE
        greet
)

target_compile_options(greet_app
        PRIVATE
        -Wall -Wextra -pedantic -g
)

include(CTest)
if (BUILD_TESTING)
    add_test(NAME greet_app_runs COMMAND greet_app)
endif ()
