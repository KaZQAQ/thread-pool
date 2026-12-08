#include <thread_pool.hpp>
#include <stdexcept>
#include <functional>
#include <memory>   
#include <atomic>   
#include <gtest/gtest.h>

TEST(ThreadPoolApi,SubmitReturnsInt) {
    ThreadPool pool(2);
    auto f = pool.submit([](){ return 42; });
    EXPECT_EQ(f.get(), 42);
}

TEST(ThreadPoolApi, SubmitReturnsVoid) {
    ThreadPool pool(2);
    auto f = pool.submit([](){});
    EXPECT_NO_THROW(f.get());
}

TEST(ThreadPoolApi, SubmitCapturedByValue) {
    ThreadPool pool(2);

    int a = 3;
    int b = 4;
    auto f = pool.submit([a, b](){ return a + b; });

    EXPECT_EQ(f.get(), 7);
}

TEST(ThreadPoolApi, SubmitStdFunctionLvalue) {
    ThreadPool pool(2);

    std::function<int()> fn = [](){return 7;};

    auto f = pool.submit(fn);

    EXPECT_EQ(f.get(), 7);
}

TEST(ThreadPoolApi, ZeroThreadsThrows) {
    EXPECT_THROW(ThreadPool(0), std::invalid_argument);
}

TEST(ThreadPoolApi, FutureCanOnlyBeConsumedOnce) {
    ThreadPool pool(2);
    auto f = pool.submit([] { return 1; });
    f.get();
    EXPECT_THROW(f.get(), std::future_error);
}

TEST(ThreadPoolConcurrency, TaskExceptionPropagates) {
    ThreadPool pool(2);

    auto f = pool.submit([]() -> int {
        throw std::runtime_error("boom");
    });

    EXPECT_THROW(f.get(), std::runtime_error);

    // 关键：池子仍然可用，说明 worker 线程没死
    auto ok = pool.submit([] { return 7; });
    EXPECT_EQ(ok.get(), 7);
}

TEST(ThreadPoolConcurrency, EveryTaskRunsExactlyOnce) {
    ThreadPool pool(10);
    constexpr int kTasks = 1000;
    std::atomic<int> executed{0};

    std::vector<std::future<void>> futures;
    futures.reserve(kTasks);
    for (int i = 0; i < kTasks; ++i) {
        futures.push_back(pool.submit([&executed] { ++executed; }));
    }
    for (auto& f : futures) f.get();   // 确保全部跑完再断言

    EXPECT_EQ(executed.load(), kTasks);
}

TEST(ThreadPoolApi, SubmitMoveOnlyCallable) {
    ThreadPool pool(2);

    auto p = std::make_unique<int>(41);
    auto f = pool.submit([p = std::move(p)] { return *p + 1; }); 

    EXPECT_EQ(f.get(), 42);
}

TEST(ThreadPoolShutdown, SubmitAfterStopThrows) {  
    ThreadPool pool(2);

    pool.stop();

    EXPECT_THROW(pool.submit([] { return 1; }), std::runtime_error);
}

TEST(ThreadPoolShutdown, QueuedTasksDrainBeforeStop) {
    ThreadPool pool(1);                 // 只给 1 个 worker，任务必然排队
    std::atomic<int> n{0};
    for (int i = 0; i < 10; ++i) {
        pool.submit([&n] { ++n; });
    }
    pool.stop();
    EXPECT_EQ(n.load(), 10);
}

TEST(ThreadPoolShutdown, StopFromInsideWorker) {
    ThreadPool pool(2);

    auto f = pool.submit([&pool] {
        pool.stop();          // 在 worker 线程里关闭自己
    });

    EXPECT_NO_THROW(f.get());
}

TEST(ThreadPoolShutdown, DestroyFromInsideWorker) {
    auto pool = std::make_unique<ThreadPool>(2);
    ThreadPool* raw = pool.get();

    auto f = raw->submit([&pool] {
        pool.reset();                 // 在 worker 线程上析构池子
    });

    EXPECT_NO_THROW(f.get());         // 修复前：进程 terminate，根本到不了这行
    EXPECT_EQ(pool, nullptr);
}