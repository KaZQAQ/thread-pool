find_package(CUDAToolkit REQUIRED)

# 进程内压测 + TCP 网络压测
add_executable(thread_pool_serving
    main.cpp
    cuda_mlp.cu
)
add_executable(thread_pool_serving_netbench
    netbench.cpp
    cuda_mlp.cu
)
add_executable(thread_pool_serving_server
    server_main.cpp
    cuda_mlp.cu
)

foreach(tgt IN ITEMS thread_pool_serving thread_pool_serving_netbench thread_pool_serving_server)
    target_include_directories(${tgt} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(${tgt} PRIVATE
        thread_pool::thread_pool
        CUDA::cudart
    )
    # 仅对 C++ 编译单元启用告警；nvcc 生成的 stub 代码在 -Wpedantic 下会刷屏
    target_compile_options(${tgt} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:${THREAD_POOL_WARNINGS}>)
    set_target_properties(${tgt} PROPERTIES
        CUDA_STANDARD 17
        CUDA_STANDARD_REQUIRED ON
    )
endforeach()
