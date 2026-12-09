#pragma once

#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <queue>

template <typename T>
class ThreadSafeQueue {
public:
    ThreadSafeQueue() = default;

    ThreadSafeQueue(const ThreadSafeQueue&) = delete;
    ThreadSafeQueue& operator=(const ThreadSafeQueue&) = delete;

    // 只在"确实有线程在等待"时才唤醒：
    //   - 有等待者：唤醒一个，保证并行度
    //   - 没人等待：不调用 notify，避免空转时的 futex 风暴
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

    bool wait_and_pop(T& value) {
        std::unique_lock<std::mutex> lk(mutex_);
        ++waiters_;
        cv_.wait(lk, [&] { return !queue_.empty() || closed_; });
        --waiters_;

        if (queue_.empty()) return false;
        value = std::move(queue_.front());
        queue_.pop();
        return true;
    }

    void close() {
        {
            std::lock_guard lk(mutex_);
            closed_ = true;
        }
        cv_.notify_all();
    }

private:
    std::queue<T> queue_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::size_t waiters_ = 0;   // 正在 cv_ 上等待的线程数，受 mutex_ 保护
    bool closed_ = false;
};
