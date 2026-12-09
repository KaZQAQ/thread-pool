#include <thread_pool.hpp>
#include <work_stealing_pool.hpp>

#include <atomic>
#include <functional>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

#include <gtest/gtest.h>

// ---------------------------------------------------------------------------
// 一套契约，两个实现：
//   ThreadPool         —— 单全局队列
//   WorkStealingPool   —— 每 worker 本地队列 + 偷取
// 同一份用例对两者各实例化一次，行为不一致即测试失败。
// ---------------------------------------------------------------------------
using PoolTypes = ::testing::Types<ThreadPool, WorkStealingPool>;

// TYPED_TEST_SUITE 的名字生成器要求是"带成员模板 GetName<T>(int) 的类"
struct PoolName {
    template <typename T>
    static std::string GetName(int) {
        if constexpr (std::is_same_v<T, ThreadPool>) {
            return "ThreadPool";
        } else {
            return "WorkStealingPool";
        }
    }
};

template <typename T>
class PoolApi : public ::testing::Test {};
TYPED_TEST_SUITE(PoolApi, PoolTypes, PoolName);

template <typename T>
class PoolConcurrency : public ::testing::Test {};
TYPED_TEST_SUITE(PoolConcurrency, PoolTypes, PoolName);

template <typename T>
class PoolShutdown : public ::testing::Test {};
TYPED_TEST_SUITE(PoolShutdown, PoolTypes, PoolName);

// ---------------------------------------------------------------------------
// API 契约
// ---------------------------------------------------------------------------
TYPED_TEST(PoolApi, SubmitReturnsInt) {
    TypeParam pool(2);
    auto f = pool.submit([] { return 42; });
    EXPECT_EQ(f.get(), 42);
}

TYPED_TEST(PoolApi, SubmitReturnsVoid) {
    TypeParam pool(2);
    auto f = pool.submit([] {});
    EXPECT_NO_THROW(f.get());
}

TYPED_TEST(PoolApi, SubmitCapturedByValue) {
    TypeParam pool(2);

    int a = 3;
    int b = 4;
    auto f = pool.submit([a, b] { return a + b; });

    EXPECT_EQ(f.get(), 7);
}

TYPED_TEST(PoolApi, SubmitStdFunctionLvalue) {
    TypeParam pool(2);

    std::function<int()> fn = [] { return 7; };
    auto f = pool.submit(fn);

    EXPECT_EQ(f.get(), 7);
}

TYPED_TEST(PoolApi, ZeroThreadsThrows) {
    EXPECT_THROW(TypeParam(0), std::invalid_argument);
}

TYPED_TEST(PoolApi, FutureCanOnlyBeConsumedOnce) {
    TypeParam pool(2);
    auto f = pool.submit([] { return 1; });
    f.get();
    EXPECT_THROW(f.get(), std::future_error);
}

TYPED_TEST(PoolApi, SubmitMoveOnlyCallable) {
    TypeParam pool(2);

    auto p = std::make_unique<int>(41);
    auto f = pool.submit([p = std::move(p)] { return *p + 1; });

    EXPECT_EQ(f.get(), 42);
}

// ---------------------------------------------------------------------------
// 并发正确性
// ---------------------------------------------------------------------------
TYPED_TEST(PoolConcurrency, TaskExceptionPropagates) {
    TypeParam pool(2);

    auto f = pool.submit([]() -> int {
        throw std::runtime_error("boom");
    });

    EXPECT_THROW(f.get(), std::runtime_error);

    // 关键：池子仍然可用，说明 worker 线程没死
    auto ok = pool.submit([] { return 7; });
    EXPECT_EQ(ok.get(), 7);
}

TYPED_TEST(PoolConcurrency, EveryTaskRunsExactlyOnce) {
    TypeParam pool(10);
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

// ---------------------------------------------------------------------------
// 关闭与生命周期
// ---------------------------------------------------------------------------
TYPED_TEST(PoolShutdown, SubmitAfterStopThrows) {
    TypeParam pool(2);

    pool.stop();

    EXPECT_THROW(pool.submit([] { return 1; }), std::runtime_error);
}

TYPED_TEST(PoolShutdown, QueuedTasksDrainBeforeStop) {
    TypeParam pool(1);                  // 只给 1 个 worker，任务必然排队
    std::atomic<int> n{0};
    for (int i = 0; i < 10; ++i) {
        pool.submit([&n] { ++n; });
    }
    pool.stop();
    EXPECT_EQ(n.load(), 10);
}

TYPED_TEST(PoolShutdown, StopFromInsideWorker) {
    TypeParam pool(2);

    auto f = pool.submit([&pool] {
        pool.stop();                    // 在 worker 线程里关闭自己
    });

    EXPECT_NO_THROW(f.get());
}

TYPED_TEST(PoolShutdown, DestroyFromInsideWorker) {
    auto pool = std::make_unique<TypeParam>(2);
    TypeParam* raw = pool.get();

    auto f = raw->submit([&pool] {
        pool.reset();                   // 在 worker 线程上析构池子
    });

    EXPECT_NO_THROW(f.get());
    EXPECT_EQ(pool, nullptr);
}
