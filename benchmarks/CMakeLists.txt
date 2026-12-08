find_package(benchmark REQUIRED)

add_executable(thread_pool_bench
    bench_thread_pool.cpp
)

target_link_libraries(thread_pool_bench PRIVATE
    thread_pool::thread_pool
    benchmark::benchmark_main
)

target_compile_options(thread_pool_bench PRIVATE ${THREAD_POOL_WARNINGS})