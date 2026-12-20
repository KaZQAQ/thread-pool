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
- 五套 CMake preset：`debug` / `release` / `asan` / `tsan` / `bench`，另提供 `serving`（需 CUDA）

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

`WorkStealingPool` 的每条队列各自持有独立的 `mutex` 与 `condition_variable`：提交只锁目标队列，
空闲 worker 睡在自己的队列上。跨队列唤醒不可行，因此等待带 500 µs 超时，醒来后重试偷取；
超时同时兜底了关闭通知可能丢失的窗口。

> 提交路径同样遵守这条原则：`enqueue` 在发布任务之后不再访问 `this`，只使用入口处
> 拷贝出来的 `state_` 局部副本。否则"任务里析构池子"会与"`submit` 还在读成员变量"竞争。

### 3. 关闭语义

| 场景 | 行为 |
| --- | --- |
| 主线程调用 `stop()` | 排空队列后返回 |
| worker 内调用 `stop()` | detach 自身后返回，剩余任务由该 worker 继续处理 |
| 关闭后调用 `submit()` | 抛 `std::runtime_error` |
| 与 `stop()` 并发的 `submit()` | 要么被接受并在 `stop()` 返回前执行完，要么抛异常；不会遗留任务 |
| 串行重复调用 `stop()` | 安全 |

关闭路径上有一个容易忽略的细节：**置位 `closed` 必须在条件变量的 mutex 保护下完成**。
worker 的等待谓词是 `closed \|\| pending > 0`，谓词检查与 `cv.wait` 之间不是原子的；
不持锁置位会让通知落在"已检查谓词、尚未进入等待"的窗口里，造成永久挂起。
（`WorkStealingPool` 用 20000 轮 create/stop 压测稳定复现过这个缺陷。）

### 4. 两种调度策略

| 维度 | `ThreadPool` | `WorkStealingPool` |
| --- | --- | --- |
| 队列 | 1 个全局队列 | N 个 worker 本地队列 |
| 提交 | 直接入全局队列 | 轮转投递到 `next++ % N`，只锁目标队列 |
| 取任务 | FIFO | 本地 LIFO + 跨队列 FIFO 偷取 |
| 锁竞争 | 所有生产者争同一把 | 提交分散到 N 把锁，偷取用 `try_lock` |
| 唤醒 | 全局条件变量 | 每队列独立条件变量 + 500 µs 超时重试偷取 |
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
- `WorkStealingPool` 的空闲 worker 使用 500 µs 超时等待来定期重试偷取，
  空闲时存在轻微轮询开销；事件驱动唤醒是后续优化方向
- 不支持任务取消、优先级与定时任务

## 性能

环境：WSL2 / Ubuntu 24.04，Intel i9-13900HX（16 核 32 线程，P+E 混合架构），
GCC 13.3 `-O3 -DNDEBUG`；Google Benchmark 3 次重复取中位数，运行负载 < 1。
负载：64 个任务，每个约 0.3 ms 浮点运算。

### 并行计算加速比

同一进程内交替运行两个实现，避免机器状态漂移（64 个任务，每个约 0.3 ms）。

| 线程数 | 1 | 2 | 4 | 8 | 16 |
| --- | --- | --- | --- | --- | --- |
| 串行基线 | 23.86 ms | — | — | — | — |
| `ThreadPool` | 23.39 ms | 11.72 ms | 6.00 ms | 3.37 ms | 3.08 ms |
| **加速比** | 1.02x | 2.04x | 3.98x | 7.08x | **7.75x** |
| `WorkStealingPool` | 22.67 ms | 12.03 ms | 6.07 ms | 3.49 ms | 3.13 ms |
| **加速比** | 1.05x | 1.98x | 3.93x | 6.84x | **7.62x** |

两者差距在 3% 以内：任务粒度均匀、单一生产者时，全局队列本身就是有效的负载均衡器，
work-stealing 不会更快，但也没有额外代价。

![线程池并行加速比](docs/charts/pool_scaling.svg)

### 任务粒度不均

64 个任务中 8 个长任务（8 倍工作量）、56 个短任务（1/8 倍），单一生产者。

| 线程数 | 1 | 2 | 4 | 8 | 16 |
| --- | --- | --- | --- | --- | --- |
| `ThreadPool` | 25.46 ms | 14.71 ms | 8.30 ms | 7.07 ms | 6.17 ms |
| `WorkStealingPool` | 24.53 ms | 13.81 ms | 8.04 ms | 5.98 ms | 6.93 ms |
| WS / Global | 1.04x | 1.07x | 1.03x | 1.18x | 0.89x |

差异基本在噪声范围内，16 线程下 WS 略慢：本地队列仍可能出现长任务堆积，
而全局队列天然把所有 worker 拉到同一个队头。

### 多生产者提交

8 个 worker，P 个生产者线程各提交 500 个空任务。这是 work-stealing 真正占优的场景。

| 生产者数 | 1 | 2 | 4 | 8 |
| --- | --- | --- | --- | --- |
| `ThreadPool` | 7.23 ms | 12.18 ms | 26.19 ms | 50.49 ms |
| `WorkStealingPool` | 5.91 ms | 7.70 ms | 4.07 ms | 4.38 ms |
| **提升** | 1.22x | 1.58x | **6.44x** | **11.53x** |

原因：`ThreadPool` 的所有生产者竞争同一把队列锁，耗时随生产者数量近似线性增长；
`WorkStealingPool` 的提交只锁目标 worker 的队列（轮转分配），因此能随生产者数量横向扩展。

![多生产者提交耗时](docs/charts/pool_producers.svg)

### 调度开销

空任务的每任务延迟随线程数上升，约 **1 µs（单 worker）到 10~16 µs（多 worker）**，
主要来自线程唤醒与调度切换，两个实现处于同一量级。

> 经验值：任务本身比调度开销（约 10 µs）短得多时，使用线程池是负优化。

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

修复后并行加速比恢复，空任务开销与"每次通知"相近。
教训：**单一微基准的改善有可能是另一个更重要负载的退化，性能优化必须同时看多个指标。**

### 该用哪个实现

| 场景 | 建议 |
| --- | --- |
| 单生产者、任务粒度均匀 | 两者等价，选实现更简单的 `ThreadPool` |
| 多生产者并发提交 | `WorkStealingPool`，最多约 10 倍优势 |
| 任务时长差异很大 | 两者接近，差异在噪声范围内 |
| 任务短于约 10 µs | 都不合适，调度开销超过任务本身 |

## 应用：动态批处理推理服务

`examples/serving/` 在线程池之上实现了一个最小的推理服务：线程池负责请求预处理与后处理，
`BatchScheduler` 在时间窗口内把并发请求攒成 batch，交给 CUDA MLP 在 GPU 上执行。

实测环境：WSL2 / Ubuntu 24.04，RTX 4060 Laptop 8.6 GB，CUDA 12.0。
64 个并发客户端、`max_delay = 2 ms` 时：

| 配置 | QPS | p50 延迟 | p99 延迟 | 平均 batch |
| --- | --- | --- | --- | --- |
| 不批处理（`max_batch = 1`） | 7,304 | 7,644 µs | 15,057 µs | 1.0 |
| 动态批处理（`max_batch = 64`） | 57,387 | 971 µs | 2,647 µs | 17.7 |
| 动态批处理（`max_delay = 2 ms`） | 70,650 | 742 µs | 1,863 µs | 21.9 |

- 动态批处理把 QPS 提升约 **7.9 倍**，同时 p50 下降约 8 倍（批量执行摊薄了每请求的调度与 CUDA 开销）
- 低并发（8 客户端）时批窗口变成纯延迟税：每多等 1 ms，p50 增加约 1 ms
- GPU 实现与 CPU 参考实现的最大误差 < 1e-6；构建开关 `THREAD_POOL_BUILD_SERVING`（默认 OFF）
- 另提供极简 TCP 前端与网络端到端压测：64 客户端下动态批处理 QPS 从 8.3k 提升到 53k（约 6.4 倍）

详见 [examples/serving/README.md](examples/serving/README.md)。

## 项目结构

```
include/thread_pool.hpp              全局队列实现
include/work_stealing_pool.hpp       每 worker 本地队列 + 偷取
include/thread_safe_queue.hpp        关闭感知的任务队列（按等待者数量决定是否唤醒）
src/main.cpp                         示例程序
tests/test_pool.cpp                  26 个用例（typed test 覆盖两种实现）
benchmarks/bench_thread_pool.cpp     调度开销、并行加速比、手写线程对照
examples/serving/                    动态批处理推理服务（线程池 + CUDA MLP）
CMakePresets.json                    debug / release / asan / tsan / bench / serving
scripts/run-tsan.sh                  TSan 构建与测试（关闭 ASLR）
.github/workflows/ci.yml             5 个 job 的 CI 矩阵
```

## Roadmap

- [x] Google Benchmark 基准测试（调度开销、加速比、手写线程对照）
- [x] Work-stealing 调度（第二种实现，与全局队列共用同一套契约）
- [x] 任务粒度不均与多生产者场景的基准
- [x] `WorkStealingPool` 提交路径去掉全局锁（按队列加锁 + 按队列唤醒）
- [x] 动态批处理推理服务示例（C++17 + CUDA，见 examples/serving）
- [ ] 空闲 worker 的事件驱动唤醒（替代 500 µs 超时轮询）
- [ ] 任务取消
- [x] 推理服务的 TCP 前端（回环测试，见 examples/serving）
- [ ] 多 CUDA stream / 模型副本并发执行 batch

## License

MIT
