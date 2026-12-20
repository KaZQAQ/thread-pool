cmake_minimum_required(VERSION 3.20)

project(thread_pool
    VERSION 1.0.0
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

option(THREAD_POOL_BUILD_SERVING "Build the dynamic batching inference example (requires CUDA)" OFF)
if(THREAD_POOL_BUILD_SERVING)
    if(NOT DEFINED CMAKE_CUDA_ARCHITECTURES)
        set(CMAKE_CUDA_ARCHITECTURES native)
    endif()
    enable_language(CUDA)
    add_subdirectory(examples/serving)
endif()

# ---------- 安装与导出 ----------
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

install(TARGETS thread_pool
    EXPORT thread_poolTargets)

install(DIRECTORY include/
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

install(EXPORT thread_poolTargets
    FILE thread_poolTargets.cmake
    NAMESPACE thread_pool::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/thread_pool)

write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/thread_poolConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion)

configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/thread_poolConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/thread_poolConfig.cmake"
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/thread_pool)

install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/thread_poolConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/thread_poolConfigVersion.cmake"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/thread_pool)