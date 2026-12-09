find_package(GTest REQUIRED)

add_executable(thread_pool_tests
    test_pool.cpp
)

target_link_libraries(thread_pool_tests PRIVATE
    thread_pool::thread_pool
    GTest::gtest
    GTest::gtest_main
)

target_compile_options(thread_pool_tests PRIVATE ${THREAD_POOL_WARNINGS})

# 把每个 TEST 注册成独立的 ctest 条目。
#
# 这里用 gtest_add_tests（源码解析）而不是 gtest_discover_tests（运行二进制枚举），原因：
#   1. CMake 3.28 的 gtest_discover_tests 无法解析 GoogleTest 1.14 为类型化测试输出的
#      "# TypeParam = ..." 注释，会把注释拼进用例名。
#   2. 源码解析不需要在构建期执行测试二进制，对 TSan 构建更友好。
# 类型化测试会被解析成 PoolApi/*.Xxx 的形式，过滤器同时覆盖所有实现。
include(GoogleTest)
gtest_add_tests(TARGET thread_pool_tests)
