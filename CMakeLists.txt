cmake_minimum_required(VERSION 3.16)
project(hwbp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(hwbp INTERFACE)
target_include_directories(hwbp INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)

if(CMAKE_PROJECT_NAME STREQUAL PROJECT_NAME)
    option(HWBP_BUILD_TESTS "build test binary" ON)
    option(HWBP_BUILD_EXAMPLES "build example binary" ON)

    if(HWBP_BUILD_TESTS)
        add_executable(hwbp_tests tests/main.cpp)
        target_link_libraries(hwbp_tests PRIVATE hwbp)
        if(MSVC)
            target_compile_options(hwbp_tests PRIVATE /W4)
        else()
            target_compile_options(hwbp_tests PRIVATE -Wall -Wextra)
        endif()
    endif()

    if(HWBP_BUILD_EXAMPLES)
        add_executable(hwbp_example example/main.cpp)
        target_link_libraries(hwbp_example PRIVATE hwbp)
        if(MSVC)
            target_compile_options(hwbp_example PRIVATE /W4)
        else()
            target_compile_options(hwbp_example PRIVATE -Wall -Wextra)
        endif()
    endif()
endif()
