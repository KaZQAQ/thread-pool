#pragma once

#include<mutex>
#include<condition_variable>
#include<queue>

template<typename T>
class ThreadSafeQueue {
    public:
        ThreadSafeQueue() = default;

        //禁用拷贝构造和拷贝赋值
        ThreadSafeQueue(const ThreadSafeQueue&) = delete;
        ThreadSafeQueue& operator=(const ThreadSafeQueue&) = delete;

        /*
        void push(T value) {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                queue_.push(std::move(value));
            }

            cv_.notify_one();
        }
        */

        //更安全的push，防止关闭后仍可push
        bool try_push(T value) {
            bool was_empty = false;
            {
                std::lock_guard lock(mutex_);
                if (closed_) return false;
                was_empty = queue_.empty();
                queue_.push(std::move(value));
            }
            if(was_empty) cv_.notify_one();
            return true;
        }

        bool wait_and_pop(T& value) {
            std::unique_lock<std::mutex> lk(mutex_);  // 1. 创建 unique_lock
            cv_.wait(lk, [&](){return !queue_.empty() || closed_;});  // 2. 使用 cv_.wait(lock, predicate) 条件是：队列非空，或者队列已经关闭
            if(queue_.empty()) return false;  // 3. 如果队列为空，说明关闭后没有剩余任务
            value = std::move(queue_.front());  // 4. 将队首元素移动到 value
            queue_.pop();  // 5. 删除队首元素
            return true;  // 6. 返回 true
        }

        void close() {
            {
                std::lock_guard lk(mutex_);
                closed_ = true;
            }
            cv_.notify_all();
        }

    private:
        std::queue<T> queue_;   //任务队列
        std::mutex mutex_;
        std::condition_variable cv_;
        bool closed_ = false;
};