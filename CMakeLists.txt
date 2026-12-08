cmake_minimum_required(VERSION 3.20)

project(thread_pool
    VERSION 1.0
    LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set(THREAD_POOL_WARNINGS -Wall -Wextra -Wpedantic)
elseif(MSVC)
    set(THREAD_POOL_WARNINGS /W4)
endif()

add_library(thread_pool INTERFACE)
add_library(thread_pool::thread_pool ALIAS thread_pool)

target_include_directories(thread_pool INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)

    

add_executable(thread_pool_demo src/main.cpp)
target_link_libraries(thread_pool_demo PRIVATE thread_pool::thread_pool)
target_compile_options(thread_pool_demo PRIVATE ${THREAD_POOL_WARNINGS})

include(CTest)
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()

option(THREAD_POOL_BUILD_BENCHMARKS "Build benchmarks" OFF)
if(THREAD_POOL_BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()