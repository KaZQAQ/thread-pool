#pragma once

// WorkStealingPool：每个 worker 拥有一条本地任务队列的线程池。
//
// 对外语义与 ThreadPool 保持一致：
//   - num_threads == 0 抛 std::invalid_argument
//   - submit 返回 std::future，任务内异常经 future 重新抛出
//   - 关闭后 submit 抛 std::runtime_error
//   - stop() 排空队列后退出
//   - 可在任意线程（包括 worker 自身）中析构：worker 只持有 shared_ptr<State>

#include <atomic>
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

    //关闭池子
    //   1. closed = true
    //   2. cv.notify_all() 唤醒所有睡眠中的 worker
    //   3. 遍历 workers_：自己 detach，其他 join
    //   参考 ThreadPool::stop() 的结构
    
    void stop() {
        // 必须在 wait_mutex 下置位 closed：
        // worker 的等待谓词是 closed || pending > 0，谓词检查与 cv.wait 之间
        // 不是原子的。若这里不持锁就置位并 notify，通知可能落在
        // "worker 检查完谓词但还没进入等待"的窗口里，导致 worker 永久睡眠。
        {
            std::lock_guard<std::mutex> lk(state_->wait_mutex);
            state_->closed.store(true);
        }
        state_->cv.notify_all();

        for (auto& t : workers_) {
            if (!t.joinable()) continue;
            if (t.get_id() == std::this_thread::get_id()) {
                t.detach();          // 自己不能 join，只能 detach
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
        std::deque<Task> tasks;   // 自己取尾部(LIFO)，被别人偷头部(FIFO)
    };

    struct State {
        explicit State(std::size_t n) : queues(n) {
            for (auto& q : queues) {
                q = std::make_unique<Queue>();
            }
        }

        std::vector<std::unique_ptr<Queue>> queues;
        std::atomic<std::size_t> pending{0};   // 队列中尚未执行的任务总数
        std::atomic<std::size_t> next{0};      // 轮转投递游标
        std::atomic<bool> closed{false};
        std::mutex wait_mutex;                 // 保护 pending 自增与等待谓词的握手
        std::condition_variable cv;
    };

    //轮转投递
    //   契约：
    //     - 成功：任务入队，pending 恰好 +1，返回 true
    //     - 已关闭：不入队、不动 pending，返回 false
    //   顺序要求：先在 wait_mutex 下检查 closed 并 ++pending，再入队，最后 notify_one
    //   异常安全：入队抛异常时要回滚 pending
    bool enqueue(Task task) {

        const std::shared_ptr<State> s = state_;
        
        // TODO
        {
            std::lock_guard<std::mutex> lk(s->wait_mutex);
            if(s->closed.load()) {
                return false;
            }
            s->pending.fetch_add(1,std::memory_order_relaxed);
        }

        const std::size_t n   = s->queues.size();
        const std::size_t idx = s->next.fetch_add(1) % n;

        try {
            std::lock_guard<std::mutex> lk(s->queues[idx]->mutex);
            s->queues[idx]->tasks.push_back(std::move(task));
        } catch (...) {
            s->pending.fetch_sub(1);
            throw;
        }

        s->cv.notify_one();
        return true;
    }

    //从自己的队列尾部取任务（LIFO）
    //   成功时 pending -1；失败返回 false
    static bool try_pop_local(const std::shared_ptr<State>& s,
                              std::size_t                   id, 
                              Task&                         out) {
        // TODO
        std::unique_lock<std::mutex> lk(s->queues[id]->mutex);
        if(s->queues[id]->tasks.empty()) return false;

        out = std::move(s->queues[id]->tasks.back());
        s->pending.fetch_sub(1);
        s->queues[id]->tasks.pop_back();
        return true;
    }

    //从其他 worker 队列的头部偷任务（FIFO）
    //   从 (id + 1) 开始遍历，try_lock 而非阻塞；成功时 pending -1
    //   约束：调用时不能持有任何队列锁
    static bool try_steal(const std::shared_ptr<State>& s,
                          std::size_t                   id, 
                          Task&                         out) {
        // TODO
        const std::size_t n = s->queues.size();

        for (std::size_t k = 1; k < n; ++k) {
            Queue& q = *s->queues[(id + k) % n];

            std::unique_lock<std::mutex> lk(q.mutex, std::try_to_lock);
            if (!lk.owns_lock()) continue;      // 锁被占用，跳过
            if (q.tasks.empty()) continue;      // 没任务，跳过

            // 这里写三行：取 front、pop_front、--pending
            out = std::move(q.tasks.front());
            q.tasks.pop_front();
            s->pending.fetch_sub(1,std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    //工作循环
    //   循环：
    //     1) try_pop_local 成功 -> 执行，continue
    //     2) try_steal     成功 -> 执行，continue
    //     3) 都没有 -> wait(wait_mutex, closed || pending > 0)
    //     4) closed && pending == 0 -> return
    static void worker_loop(std::shared_ptr<State>  s, 
                            std::size_t             id) {
        // TODO
        Task task;
        for (;;) {
            if (try_pop_local(s, id, task) || try_steal(s, id, task)) {
                task();
                continue;
            }

            std::unique_lock<std::mutex> lk(s->wait_mutex);
            s->cv.wait(lk, [&] {
                return s->closed.load() || s->pending.load() > 0;
            });

            if (s->closed.load() && s->pending.load() == 0) {
                return;
            }
        }
    }

    std::shared_ptr<State> state_;
    std::vector<std::thread> workers_;
};