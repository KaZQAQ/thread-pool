add_executable(thread_pool_serving
    main.cpp
    cuda_mlp.cu
)

find_package(CUDAToolkit REQUIRED)

target_include_directories(thread_pool_serving PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(thread_pool_serving PRIVATE
    thread_pool::thread_pool
    CUDA::cudart
)
# 仅对 C++ 编译单元启用告警；nvcc 生成的 stub 代码在 -Wpedantic 下会刷屏
target_compile_options(thread_pool_serving PRIVATE $<$<COMPILE_LANGUAGE:CXX>:${THREAD_POOL_WARNINGS}>)
set_target_properties(thread_pool_serving PROPERTIES
    CUDA_STANDARD 17
    CUDA_STANDARD_REQUIRED ON
)
