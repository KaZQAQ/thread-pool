#include <thread_pool.hpp>
#include <work_stealing_pool.hpp>

#include <atomic>
#include <thread>
#include <chrono>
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

// submit 与 stop 并发：被接受的任务不能留在没有 worker 的队列里。
// 守卫的是 enqueue 中"closed 检查 + push"与 worker 退出前 all_empty() 的锁配对。
TYPED_TEST(PoolShutdown, SubmitRacingStopNeverStrandsTasks) {
    constexpr int kRounds = 30;
    constexpr int kProducers = 4;
    constexpr int kTasksPerProducer = 50;

    for (int round = 0; round < kRounds; ++round) {
        TypeParam pool(4);
        std::atomic<int> executed{0};
        std::vector<std::vector<std::future<void>>> accepted(kProducers);

        std::vector<std::thread> producers;
        for (int p = 0; p < kProducers; ++p) {
            producers.emplace_back([&, p] {
                auto& v = accepted[static_cast<std::size_t>(p)];
                for (int i = 0; i < kTasksPerProducer; ++i) {
                    try {
                        v.push_back(pool.submit([&executed] {
                            executed.fetch_add(1, std::memory_order_relaxed);
                        }));
                    } catch (const std::runtime_error&) {
                        break;   // 池已关闭
                    }
                }
            });
        }

        std::this_thread::sleep_for(std::chrono::microseconds((round % 5) * 100));
        pool.stop();
        for (auto& t : producers) t.join();

        std::size_t accepted_count = 0;
        for (auto& v : accepted) {
            for (auto& f : v) {
                ++accepted_count;
                EXPECT_EQ(f.wait_for(std::chrono::milliseconds(0)), std::future_status::ready)
                    << "accepted task was stranded after stop() (round " << round << ")";
            }
        }
        EXPECT_EQ(accepted_count, static_cast<std::size_t>(executed.load()));
    }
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

TYPED_TEST(PoolConcurrency, TaskCleanupCanSubmitToSamePool) {
    using namespace std::chrono_literals;
    auto pool = std::make_shared<TypeParam>(1);
    auto done = std::make_shared<std::promise<void>>();
    auto completed = done->get_future();
    std::promise<void> entered, release;
    auto gate = release.get_future().share();

    // Discard the future so the worker owns the last reference to the capture.
    auto cleanup = std::shared_ptr<int>(new int, [pool, done](int* p) {
        delete p;
        pool->submit([done] { done->set_value(); });
    });
    pool->submit([cleanup = std::move(cleanup), &entered, gate] {
        entered.set_value();
        gate.wait();
    });
    entered.get_future().wait();
    auto next = pool->submit([] {});
    release.set_value();
    ASSERT_EQ(completed.wait_for(3s), std::future_status::ready);
    ASSERT_EQ(next.wait_for(3s), std::future_status::ready);
    pool->stop();
}
