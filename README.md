# thread_pool

[![CI](https://github.com/KaZQAQ/thread-pool/actions/workflows/ci.yml/badge.svg)](https://github.com/KaZQAQ/thread-pool/actions/workflows/ci.yml)
![C++17](https://img.shields.io/badge/C%2B%2B-17-blue)
![header-only](https://img.shields.io/badge/header--only-yes-brightgreen)

一个 header-only 的 C++17 线程池。**13 个 GoogleTest 用例**覆盖 API 契约、并发正确性与
关闭语义；CI 在 GCC 13 上覆盖 Debug、Release、ASan/UBSan、TSan 四种配置，
并用 Clang 做额外编译验证。

A header-only C++17 thread pool with a GoogleTest suite and a GCC/Clang CI matrix
running Debug, Release, ASan/UBSan and TSan builds.

## 特性

- `submit()` 接受任意可调用对象（lambda、函数指针、`std::function`、**move-only 可调用对象**），返回 `std::future`
- 任务内的异常不会终止进程，而是通过 `future::get()` 重新抛出
- 关闭语义明确：排空已提交的任务后退出；关闭后提交抛 `std::runtime_error`
- worker 持有任务队列的共享所有权，因此**池子可以在 worker 线程内部被析构**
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

ThreadPool pool(4);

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

worker 捕获的是任务队列的 `shared_ptr`，而不是 `ThreadPool` 的 `this`：

```cpp
workers_.emplace_back([tasks = tasks_] {
    std::function<void()> task;
    while (tasks->wait_and_pop(task)) task();
});
```

因此池子对象被销毁后，worker 仍可安全访问队列。`stop()` 检测到调用者本身是 worker 时
对它执行 `detach()`——`join()` 自身会抛 `std::system_error`，而销毁仍处于 joinable 状态的
`std::thread` 会触发 `std::terminate`；其余 worker 正常 `join()`。

### 3. 关闭语义

| 场景 | 行为 |
| --- | --- |
| 主线程调用 `stop()` | 排空队列后返回 |
| worker 内调用 `stop()` | detach 自身后返回，剩余任务由该 worker 继续处理 |
| 关闭后调用 `submit()` | 抛 `std::runtime_error` |
| 串行重复调用 `stop()` | 安全 |

## 测试

| 套件 | 用例 |
| --- | --- |
| `ThreadPoolApi`（7） | `SubmitReturnsInt`、`SubmitReturnsVoid`、`SubmitCapturedByValue`、`SubmitStdFunctionLvalue`、`ZeroThreadsThrows`、`FutureCanOnlyBeConsumedOnce`、`SubmitMoveOnlyCallable` |
| `ThreadPoolConcurrency`（2） | `TaskExceptionPropagates`、`EveryTaskRunsExactlyOnce` |
| `ThreadPoolShutdown`（4） | `SubmitAfterStopThrows`、`QueuedTasksDrainBeforeStop`、`StopFromInsideWorker`、`DestroyFromInsideWorker` |

CI 矩阵：GCC 13 × {Debug, Release, ASan/UBSan, TSan} + Clang × Debug。
并发与关闭相关用例在 Debug 构建下额外重复 50 次（`ctest --repeat until-fail:50`）。

## 已知限制

- `stop()` 与析构不是线程安全的，必须串行调用，不可并发触发
- 在 worker 内调用 `stop()` 时，该调用返回不代表队列已排空
- 不支持任务取消、优先级与定时任务

## 性能

环境：WSL2 / Ubuntu 24.04，Intel i9-13900HX（16 核 32 线程，P+E 混合架构），
GCC 13.3 `-O3 -DNDEBUG`；Google Benchmark 3 次重复取中位数，运行负载 < 1。

### 并行计算加速比

负载：64 个任务，每个约 0.3 ms 浮点运算。

| 线程数 | 1 | 2 | 4 | 8 | 16 |
| --- | --- | --- | --- | --- | --- |
| 串行基线 | 20.5 ms | — | — | — | — |
| 线程池 | 21.2 ms | 11.1 ms | 5.86 ms | 3.38 ms | 3.28 ms |
| **加速比** | 0.97x | 1.84x | 3.49x | 6.06x | 6.24x |
| 手写线程对照 | 21.2 ms | 11.0 ms | 5.97 ms | 4.59 ms | 4.53 ms |

- 1/2/4 线程下与手写 `std::thread` 差距 < 3%：0.3 ms 粒度的任务完全摊薄了
  `packaged_task` + `std::function` 的抽象成本。
- 8 线程后加速比趋于平台（约 6.2x），该负载在本机已接近上限
  （P/E 混合架构 + 功耗墙 + WSL 调度）。8 线程以上对照组因每次迭代重建线程而失真，
  不作为池子优越性的证据。

### 调度开销

空任务（submit 后立即等待结果）的每任务延迟：

| worker 数 | 1 | 2 | 4 | 8 | 16 |
| --- | --- | --- | --- | --- | --- |
| 优化前 | 0.79 µs | 8.03 µs | 12.40 µs | 10.59 µs | 9.70 µs |
| 优化后 | 0.83 µs | 4.31 µs | 3.07 µs | 2.57 µs | 2.15 µs |

优化前空任务吞吐随 worker 数增加而下降：每次入队都调用 `notify_one()`，worker 在
睡眠与唤醒之间频繁切换，唤醒成本压过并行收益。改为**仅在队列由空变为非空时通知**后，
2 个 worker 以上的延迟下降 1.9~4.5 倍，扩展趋势由"越加越慢"变为"越加越快"。

> 任务本身短于 1 µs 时，使用线程池是负优化。

## 项目结构

```
include/thread_pool.hpp         线程池实现
include/thread_safe_queue.hpp   关闭感知的任务队列
src/main.cpp                    示例程序
tests/test_pool.cpp             13 个用例
CMakePresets.json               debug / release / asan / tsan
scripts/run-tsan.sh             TSan 构建与测试（关闭 ASLR）
.github/workflows/ci.yml        5 个 job 的 CI 矩阵
```

## Roadmap

- [ ] work-stealing 调度，改善任务粒度不均时的负载均衡
- [ ] 任务取消
- [ ] 与串行执行、`std::async`、`std::jthread` 的性能对比基准

## License

MIT
