#pragma once

// WorkStealingPool：每个 worker 拥有一条本地任务队列的线程池。
//
// 与早期版本的区别：提交路径不再有全局 mutex。
//   - 每条队列自带 mutex + condition_variable
//   - submit 只锁目标队列，然后唤醒该队列的 worker
//   - 空闲 worker 睡在自己的队列上，超时后重试偷取（保证不会永久睡死）
//
// 对外语义与 ThreadPool 一致：submit 返回 future、异常经 future 传播、
// 关闭后提交抛 std::runtime_error、stop() 排空后退出、可在任意线程析构。

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

class WorkStealingPool {
public:
    explicit WorkStealingPool(std::size_t num_threads) {
        if (num_threads == 0) {
            throw std::invalid_argument("WorkStealingPool 需要至少 1 个线程");
        }
        state_ = std::make_shared<State>(num_threads);
        workers_.reserve(num_threads);
        try {
            for (std::size_t i = 0; i < num_threads; ++i) {
                // 只捕获 state 和 id，绝不捕获 this
                workers_.emplace_back([s = state_, i] { worker_loop(s, i); });
            }
        } catch (...) {
            stop();
            throw;
        }
    }

    ~WorkStealingPool() { stop(); }

    // 关闭语义：
    //   - 已被 submit 接受的任务一定会在本函数返回前执行完（排空）
    //   - 与 stop() 并发的 submit 要么成功（随后被排空），要么抛 std::runtime_error
    //   - 这个保证不需要额外的 in-flight 计数：靠的是 enqueue 与 all_empty 共用
    //     同一把队列锁（见 enqueue 内的不变量注释）
    void stop() {
        state_->closed.store(true, std::memory_order_relaxed);

        // 每个 worker 睡在自己的队列 cv 上，必须逐个唤醒
        for (auto& q : state_->queues) {
            q->cv.notify_all();
        }

        for (auto& t : workers_) {
            if (!t.joinable()) continue;
            if (t.get_id() == std::this_thread::get_id()) {
                t.detach();
            } else {
                t.join();
            }
        }
    }

    template <typename F>
    auto submit(F&& func) -> std::future<std::invoke_result_t<F>> {
        using R = std::invoke_result_t<F>;

        auto task   = std::make_shared<std::packaged_task<R()>>(std::forward<F>(func));
        auto future = task->get_future();

        if (!enqueue([task]() mutable { (*task)(); })) {
            throw std::runtime_error("WorkStealingPool 已关闭，任务未提交");
        }
        return future;
    }

    WorkStealingPool(const WorkStealingPool&) = delete;
    WorkStealingPool& operator=(const WorkStealingPool&) = delete;

private:
    using Task = std::function<void()>;

    struct Queue {
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<Task> tasks;   // 自己取尾部(LIFO)，被别人偷头部(FIFO)
    };

    struct State {
        explicit State(std::size_t n) : queues(n) {
            for (auto& q : queues) {
                q = std::make_unique<Queue>();
            }
        }

        std::vector<std::unique_ptr<Queue>> queues;
        std::atomic<std::size_t> next{0};      // 轮转投递游标
        std::atomic<bool> closed{false};
    };

    // 轮转投递：只锁目标队列，不存在全局提交锁
    bool enqueue(Task task) {
        const std::shared_ptr<State> s = state_;
        const std::size_t idx =
            s->next.fetch_add(1, std::memory_order_relaxed) % s->queues.size();
        Queue& q = *s->queues[idx];

        // 不变量：closed 检查与 push 必须在同一把队列锁内完成。
        // worker 退出前的 all_empty() 也要锁这把队列锁，所以它要么看到刚入队的任务
        // 而继续工作，要么先完成退出检查——此时这里再读 closed 必然为 true 并拒绝提交。
        // 把检查移到锁外会重新打开"任务留在一个没有 worker 的队列里"的窗口，
        // 回归测试 SubmitRacingStopNeverStrandsTasks 会抓到。
        {
            std::lock_guard<std::mutex> lk(q.mutex);
            if (s->closed.load(std::memory_order_relaxed)) return false;
            q.tasks.push_back(std::move(task));
        }
        q.cv.notify_one();
        return true;
    }

    static bool try_pop_local(Queue& q, Task& out) {
        std::lock_guard<std::mutex> lk(q.mutex);
        if (q.tasks.empty()) return false;
        out = std::move(q.tasks.back());
        q.tasks.pop_back();
        return true;
    }

    static bool try_steal(const std::shared_ptr<State>& s, std::size_t id, Task& out) {
        const std::size_t n = s->queues.size();
        for (std::size_t k = 1; k < n; ++k) {
            Queue& q = *s->queues[(id + k) % n];

            std::unique_lock<std::mutex> lk(q.mutex, std::try_to_lock);
            if (!lk.owns_lock()) continue;
            if (q.tasks.empty()) continue;

            out = std::move(q.tasks.front());
            q.tasks.pop_front();
            return true;
        }
        return false;
    }

    static bool all_empty(const std::shared_ptr<State>& s) {
        for (auto& q : s->queues) {
            std::lock_guard<std::mutex> lk(q->mutex);
            if (!q->tasks.empty()) return false;
        }
        return true;
    }

    static void worker_loop(std::shared_ptr<State> s, std::size_t id) {
        Queue& mine = *s->queues[id];
        for (;;) {
            // 每轮独立持有任务，避免在本地队列或被窃取队列的锁内析构旧任务。
            Task task;
            if (try_pop_local(mine, task)) {
                task();
                continue;
            }
            if (try_steal(s, id, task)) {
                task();
                continue;
            }

            std::unique_lock<std::mutex> lk(mine.mutex);

            if (s->closed.load(std::memory_order_relaxed)) {
                lk.unlock();
                if (all_empty(s)) return;   // 排空后退出
                continue;
            }

            // 睡在自己的队列上。超时用于定期重试偷取：
            // 别的队列可能有活，而本队列的 cv 不会被唤醒。
            // 同时它也兜底了关闭通知可能落在"检查谓词与进入等待之间"的情况。
            mine.cv.wait_for(lk, std::chrono::microseconds(500), [&] {
                return !mine.tasks.empty() || s->closed.load(std::memory_order_relaxed);
            });
        }
    }

    std::shared_ptr<State> state_;
    std::vector<std::thread> workers_;
};
