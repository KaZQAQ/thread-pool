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

# 把每个 TEST 注册成独立的 ctest 条目
include(GoogleTest)
gtest_discover_tests(thread_pool_tests DISCOVERY_MODE PRE_TEST)