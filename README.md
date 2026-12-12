# thread_pool

[![CI](https://github.com/KaZQAQ/thread-pool/actions/workflows/ci.yml/badge.svg)](https://github.com/KaZQAQ/thread-pool/actions/workflows/ci.yml)
![C++17](https://img.shields.io/badge/C%2B%2B-17-blue)
![header-only](https://img.shields.io/badge/header--only-yes-brightgreen)

两个 header-only 的 C++17 线程池实现，共用同一套接口契约与 **26 个 GoogleTest 用例**：

- **`ThreadPool`**：单个全局任务队列
- **`WorkStealingPool`**：每个 worker 一条本地队列，轮转投递 + 本地 LIFO 取任务 + 跨队列 FIFO 偷取

CI 在 GCC 13 上覆盖 Debug、Release、ASan/UBSan、TSan 四种配置，并用 Clang 做额外编译验证。

A header-only C++17 thread pool with two scheduling strategies (global queue and
work stealing), sharing one contract and a 26-case GoogleTest suite, verified by a
GCC/Clang CI matrix running Debug, Release, ASan/UBSan and TSan builds.

## 特性

- `submit()` 接受任意可调用对象（lambda、函数指针、`std::function`、**move-only 可调用对象**），返回 `std::future`
- 任务内的异常不会终止进程，而是通过 `future::get()` 重新抛出
- 关闭语义明确：排空已提交的任务后退出；关闭后提交抛 `std::runtime_error`
- worker 持有任务队列的共享所有权，因此**池子可以在 worker 线程内部被析构**
- 两种调度策略接口一致，可通过 typed test 在同一套用例下对比
- 四套 CMake preset：`debug` / `release` / `asan` / `tsan`

## 快速开始

依赖：C++17 编译器、CMake ≥ 3.20、GoogleTest

```bash
sudo apt install libgtest-dev libgmock-dev

cmake --preset debug
cmake --build --preset debug -j"$(nproc)"
ctest --preset debug
```

TSan 预设需要关闭 ASLR（Ubuntu 24.04 默认 `vm.mmap_rnd_bits=32`，TSan 无法映射）：

```bash
cmake --preset tsan
./scripts/run-tsan.sh
```

## 作为依赖使用

```bash
cmake --install build/debug --prefix /path/to/prefix
```

```cmake
find_package(thread_pool 1.0 CONFIG REQUIRED)
target_link_libraries(your_app PRIVATE thread_pool::thread_pool)
```

头文件由导出的 target 自动提供，无需手动 `include_directories`。

## 用法

```cpp
#include <thread_pool.hpp>
#include <work_stealing_pool.hpp>

// 两种实现接口一致，可以按场景替换
ThreadPool pool(4);
// WorkStealingPool pool(4);

// 任意返回值
auto f = pool.submit([] { return 42; });
int v = f.get();                        // 42

// 任务内异常通过 future 传播，不会 terminate
auto g = pool.submit([]() -> int { throw std::runtime_error("boom"); });
try { g.get(); } catch (const std::runtime_error& e) { /* boom */ }

// move-only 可调用对象
auto p = std::make_unique<int>(41);
auto h = pool.submit([p = std::move(p)] { return *p + 1; });
int w = h.get();                        // 42

// 关闭：排空队列后退出
pool.stop();
```

## 设计

### 1. 任务封装：`packaged_task` + `shared_ptr`

```cpp
auto task    = std::make_shared<std::packaged_task<ReturnType()>>(std::forward<F>(func));
auto future  = task->get_future();
auto wrapper = [task]() mutable { (*task)(); };
```

`packaged_task` 捕获任务抛出的任何异常并存入共享状态，`future::get()` 时重新抛出——
这是 worker 循环里没有 `try/catch` 却不会 `std::terminate` 的原因。

`packaged_task` 本身不可拷贝，而任务队列存储的 `std::function<void()>` 要求可拷贝。
用 `shared_ptr` 持有 `packaged_task`，再让 wrapper 捕获这个 `shared_ptr`，就把
"不可拷贝的任务"变成了"可拷贝的句柄"。这也是 `submit()` 能接受 move-only 可调用对象的原因。

### 2. 生命周期解耦

worker 捕获的是任务队列的 `shared_ptr`，而不是线程池对象的 `this`：

```cpp
workers_.emplace_back([tasks = tasks_] {
    std::function<void()> task;
    while (tasks->wait_and_pop(task)) task();
});
```

因此池子对象被销毁后，worker 仍可安全访问队列。`stop()` 检测到调用者本身是 worker 时
对它执行 `detach()`——`join()` 自身会抛 `std::system_error`，而销毁仍处于 joinable 状态的
`std::thread` 会触发 `std::terminate`；其余 worker 正常 `join()`。

> 提交路径同样遵守这条原则：`enqueue` 在发布任务之后不再访问 `this`，只使用入口处
> 拷贝出来的 `state_` 局部副本。否则"任务里析构池子"会与"`submit` 还在读成员变量"竞争。

### 3. 关闭语义

| 场景 | 行为 |
| --- | --- |
| 主线程调用 `stop()` | 排空队列后返回 |
| worker 内调用 `stop()` | detach 自身后返回，剩余任务由该 worker 继续处理 |
| 关闭后调用 `submit()` | 抛 `std::runtime_error` |
| 串行重复调用 `stop()` | 安全 |

关闭路径上有一个容易忽略的细节：**置位 `closed` 必须在条件变量的 mutex 保护下完成**。
worker 的等待谓词是 `closed \|\| pending > 0`，谓词检查与 `cv.wait` 之间不是原子的；
不持锁置位会让通知落在"已检查谓词、尚未进入等待"的窗口里，造成永久挂起。
（`WorkStealingPool` 用 20000 轮 create/stop 压测稳定复现过这个缺陷。）

### 4. 两种调度策略

| 维度 | `ThreadPool` | `WorkStealingPool` |
| --- | --- | --- |
| 队列 | 1 个全局队列 | N 个 worker 本地队列 |
| 提交 | 直接入全局队列 | 轮转投递到 `next++ % N` |
| 取任务 | FIFO | 本地 LIFO + 跨队列 FIFO 偷取 |
| 锁竞争 | 单队列锁 | 本地几乎无争，偷取用 `try_lock` |
| 唤醒 | 全局条件变量 | 全局条件变量 |
| 缓存局部性 | 一般 | 本地 LIFO 更好 |

## 测试

同一份用例通过 `TYPED_TEST` 对两个实现各实例化一次，共 **26 个 gtest 用例**，
注册为 13 条 ctest（每条同时覆盖两个实现）。

| 套件 | 用例 |
| --- | --- |
| `PoolApi`（7） | `SubmitReturnsInt`、`SubmitReturnsVoid`、`SubmitCapturedByValue`、`SubmitStdFunctionLvalue`、`ZeroThreadsThrows`、`FutureCanOnlyBeConsumedOnce`、`SubmitMoveOnlyCallable` |
| `PoolConcurrency`（2） | `TaskExceptionPropagates`、`EveryTaskRunsExactlyOnce` |
| `PoolShutdown`（4） | `SubmitAfterStopThrows`、`QueuedTasksDrainBeforeStop`、`StopFromInsideWorker`、`DestroyFromInsideWorker` |

CI 矩阵：GCC 13 × {Debug, Release, ASan/UBSan, TSan} + Clang × Debug。
并发与关闭相关用例在 Debug 构建下额外重复 50 次（`ctest --repeat until-fail:50`）。

## 已知限制

- `stop()` 与析构不是线程安全的，必须串行调用，不可并发触发
- 在 worker 内调用 `stop()` 时，该调用返回不代表队列已排空
- `WorkStealingPool` 的 `submit` 路径使用一把全局 mutex 维护 `pending` 计数，
  多生产者场景下提交会串行化；这是已知的优化点
- 不支持任务取消、优先级与定时任务

## 性能

环境：WSL2 / Ubuntu 24.04，Intel i9-13900HX（16 核 32 线程，P+E 混合架构），
GCC 13.3 `-O3 -DNDEBUG`；Google Benchmark 3 次重复取中位数，运行负载 < 1。
负载：64 个任务，每个约 0.3 ms 浮点运算。

### 并行计算加速比

| 线程数 | 1 | 2 | 4 | 8 | 16 |
| --- | --- | --- | --- | --- | --- |
| 串行基线 | 20.3 ms | — | — | — | — |
| `ThreadPool` | 20.65 ms | 10.66 ms | 6.39 ms | 4.10 ms | 3.12 ms |
| **加速比** | 0.98x | 1.90x | 3.17x | 4.94x | **6.49x** |
| `WorkStealingPool` | 19.89 ms | 10.27 ms | 5.70 ms | 3.90 ms | 3.46 ms |
| **加速比** | 1.02x | 1.97x | 3.56x | 5.20x | **5.86x** |
| 手写 `std::thread` 对照 | 22.20 ms | 10.62 ms | 6.82 ms | 4.11 ms | 4.26 ms |
| 对照加速比 | 0.91x | 1.91x | 2.97x | 4.93x | 4.76x |

结论：

- 两个实现都接近手写线程的加速比上界；16 线程约 6x，此时瓶颈是本机的 P/E 混合架构与
  功耗墙，而不是池的实现。
- **本负载下 work-stealing 没有显著优势**：单一生产者、任务粒度均匀时，全局队列本身就是
  一个有效的负载均衡器。

### 任务粒度不均与多生产者

为验证"偷取只在负载不均时才有收益"这一假设，补充了两组基准。

**混合粒度**：64 个任务中 8 个长任务（8 倍工作量）、56 个短任务（1/8 倍），单一生产者。

| 线程数 | 1 | 2 | 4 | 8 | 16 |
| --- | --- | --- | --- | --- | --- |
| `ThreadPool` | 30.07 ms | 16.28 ms | 9.10 ms | 6.79 ms | 6.63 ms |
| `WorkStealingPool` | 31.45 ms | 15.85 ms | 8.86 ms | 6.97 ms | 7.86 ms |

**多生产者竞争**：8 个 worker，P 个生产者线程各提交 500 个空任务。

| 生产者数 | 1 | 2 | 4 | 8 |
| --- | --- | --- | --- | --- |
| `ThreadPool` | 7.58 ms | 13.20 ms | 29.06 ms | 47.32 ms |
| `WorkStealingPool` | 10.25 ms | 14.48 ms | 31.25 ms | 54.31 ms |

结论：

- 混合粒度下两者基本持平；多生产者下 `WorkStealingPool` 反而更慢（0.74~0.93 倍）。
- 根因：`WorkStealingPool::submit` 需要在一把全局 mutex 下维护 `pending` 计数，
  所有生产者仍然串行通过同一个点，轮转投递省下的队列锁被这把锁抵消。
- 这是一个**负结果**，但它说明了两件事：全局队列在单生产者场景下已经是有效的均衡器；
  而 work-stealing 的收益要想兑现，必须先把提交路径的全局锁去掉。

### 该用哪个实现

- 单生产者、任务粒度均匀或混合：`ThreadPool` 足够，提交路径更简单。
- 需要按 worker 本地性组织任务，或等提交路径的全局锁去掉之后：`WorkStealingPool`。
- 两个实现都不适合微秒级任务（调度开销约 10 µs/任务）。

### 调度开销

空任务（submit 后立即等待结果）的每任务延迟：

| worker 数 | 1 | 2 | 4 | 8 | 16 |
| --- | --- | --- | --- | --- | --- |
| `ThreadPool` | 0.87 µs | 5.33 µs | 12.50 µs | 10.43 µs | 9.78 µs |
| `WorkStealingPool` | 0.74 µs | 8.87 µs | 13.00 µs | 10.46 µs | 9.61 µs |

结论：

- 单 worker 时约 0.8 µs/任务，这是 `submit` + 入队 + 出队 + `future` 通知的固定成本。
- 多 worker 时升到约 10 µs，主要来自线程唤醒（futex）与调度切换，而非队列操作本身。
- 空任务下 `WorkStealingPool` 没有优势：它的提交路径需要一把全局 mutex 维护 `pending`，
  在单生产者场景下反而引入额外串行点。
- **经验值：任务本身比调度开销（约 10 µs）短得多时，使用线程池是负优化。**

### 一次被基准测试纠正的"优化"

早期版本为了降低空任务开销，把入队通知从"每次 push 都 `notify_one`"改成了
"仅在队列由空变非空时通知"。空任务微基准因此变好（8~12 µs → 2~4 µs），
但**并行加速比被彻底破坏**：队列非空时不再唤醒任何人，结果只有一个 worker 在干活，
1~16 线程耗时全部停留在 20.4 ms。

加入并行加速比基准后暴露了这次回归。最终方案是**只在确有线程在等待时才通知**：

```cpp
bool try_push(T value) {
    bool has_waiters = false;
    {
        std::lock_guard lock(mutex_);
        if (closed_) return false;
        has_waiters = waiters_ > 0;
        queue_.push(std::move(value));
    }
    if (has_waiters) cv_.notify_one();
    return true;
}
```

修复后并行加速比恢复（16 线程 6.49x），空任务开销与"每次通知"相近。
教训：**单一微基准的改善有可能是另一个更重要负载的退化，性能优化必须同时看多个指标。**

## 项目结构

```
include/thread_pool.hpp              全局队列实现
include/work_stealing_pool.hpp       每 worker 本地队列 + 偷取
include/thread_safe_queue.hpp        关闭感知的任务队列（按等待者数量决定是否唤醒）
src/main.cpp                         示例程序
tests/test_pool.cpp                  26 个用例（typed test 覆盖两种实现）
benchmarks/bench_thread_pool.cpp     调度开销、并行加速比、手写线程对照
CMakePresets.json                    debug / release / asan / tsan / bench
scripts/run-tsan.sh                  TSan 构建与测试（关闭 ASLR）
.github/workflows/ci.yml             5 个 job 的 CI 矩阵
```

## Roadmap

- [x] Google Benchmark 基准测试（调度开销、加速比、手写线程对照）
- [x] Work-stealing 调度（第二种实现，与全局队列共用同一套契约）
- [x] 任务粒度不均与多生产者场景的基准（结论：当前实现无优势，见上文）
- [ ] `WorkStealingPool` 提交路径去掉全局 `pending` 锁——这是它当前的主要瓶颈
- [ ] 任务取消

## License

MIT
