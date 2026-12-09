#include "thread_pool.hpp"
#include "work_stealing_pool.hpp"

#include <benchmark/benchmark.h>

#include <atomic>
#include <cmath>
#include <future>
#include <thread>
#include <vector>

namespace {

// 每个任务的工作量：kWork 次 sqrt，约 0.3~0.4 ms，远大于调度开销
constexpr int kWork = 1 << 18;
constexpr int kChunks = 64;
constexpr int kEmptyTasks = 2000;

// 串行与并行基准共用同一个工作单元，保证可比性
double compute_work(int n) {
    double acc = 0.0;
    for (int i = 0; i < n; ++i) {
        acc += std::sqrt(static_cast<double>(i));
    }
    return acc;
}

// 对照组：每个线程只写自己的槽位，并按 cache line 填充，避免伪共享
struct alignas(64) Padded {
    double value = 0.0;
    char pad[64 - sizeof(double)];
};

// 通用：空任务吞吐（submit + 入队 + 出队 + 执行 + future 通知）
template <typename Pool>
void EmptyTaskThroughput(benchmark::State& state) {
    const int threads = static_cast<int>(state.range(0));

    Pool pool(threads);
    std::atomic<int> done{0};

    for (auto _ : state) {
        std::vector<std::future<void>> futures;
        futures.reserve(kEmptyTasks);
        for (int i = 0; i < kEmptyTasks; ++i) {
            futures.emplace_back(pool.submit([&done] {
                done.fetch_add(1, std::memory_order_relaxed);
            }));
        }
        for (auto& f : futures) {
            f.get();
        }
        benchmark::DoNotOptimize(done.load(std::memory_order_relaxed));
    }
    state.SetItemsProcessed(state.iterations() * kEmptyTasks);
}

// 通用：固定总工作量的并行计算
template <typename Pool>
void ParallelWorkload(benchmark::State& state) {
    const int threads = static_cast<int>(state.range(0));

    Pool pool(threads);

    for (auto _ : state) {
        std::vector<std::future<double>> futures;
        futures.reserve(kChunks);
        for (int i = 0; i < kChunks; ++i) {
            futures.emplace_back(pool.submit([i] { return compute_work(kWork + i); }));
        }
        double acc = 0.0;
        for (auto& f : futures) {
            acc += f.get();
        }
        benchmark::DoNotOptimize(acc);
    }
    state.SetItemsProcessed(state.iterations() * kChunks);
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. 调度开销：两个实现的空任务吞吐对比
// ---------------------------------------------------------------------------
void BM_EmptyTask_Global(benchmark::State& state) {
    EmptyTaskThroughput<ThreadPool>(state);
}

void BM_EmptyTask_WorkStealing(benchmark::State& state) {
    EmptyTaskThroughput<WorkStealingPool>(state);
}

// ---------------------------------------------------------------------------
// 2. 串行基线
// ---------------------------------------------------------------------------
void BM_SerialWorkload(benchmark::State& state) {
    for (auto _ : state) {
        double acc = 0.0;
        for (int i = 0; i < kChunks; ++i) {
            acc += compute_work(kWork + i);
        }
        benchmark::DoNotOptimize(acc);
    }
    state.SetItemsProcessed(state.iterations() * kChunks);
}

// ---------------------------------------------------------------------------
// 3. 并行加速比：两个实现对比
// ---------------------------------------------------------------------------
void BM_Parallel_Global(benchmark::State& state) {
    ParallelWorkload<ThreadPool>(state);
}

void BM_Parallel_WorkStealing(benchmark::State& state) {
    ParallelWorkload<WorkStealingPool>(state);
}

// ---------------------------------------------------------------------------
// 4. 对照组：手写 std::thread（说明加速比上限由机器决定）
// ---------------------------------------------------------------------------
void BM_RawThreads(benchmark::State& state) {
    const int threads = static_cast<int>(state.range(0));

    for (auto _ : state) {
        std::vector<Padded> results(static_cast<std::size_t>(threads));
        std::vector<std::thread> workers;

        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&results, t, threads] {
                double acc = 0.0;
                for (int i = t; i < kChunks; i += threads) {
                    acc += compute_work(kWork + i);
                }
                results[static_cast<std::size_t>(t)].value = acc;
            });
        }
        for (auto& th : workers) {
            th.join();
        }

        double acc = 0.0;
        for (auto& r : results) {
            acc += r.value;
        }
        benchmark::DoNotOptimize(acc);
    }
    state.SetItemsProcessed(state.iterations() * kChunks);
}

BENCHMARK(BM_EmptyTask_Global)->Arg(1)->Arg(2)->Arg(4)->Arg(8)->Arg(16);
BENCHMARK(BM_EmptyTask_WorkStealing)->Arg(1)->Arg(2)->Arg(4)->Arg(8)->Arg(16);
BENCHMARK(BM_SerialWorkload);
BENCHMARK(BM_Parallel_Global)->Arg(1)->Arg(2)->Arg(4)->Arg(8)->Arg(16);
BENCHMARK(BM_Parallel_WorkStealing)->Arg(1)->Arg(2)->Arg(4)->Arg(8)->Arg(16);
BENCHMARK(BM_RawThreads)->Arg(1)->Arg(2)->Arg(4)->Arg(8)->Arg(16);
