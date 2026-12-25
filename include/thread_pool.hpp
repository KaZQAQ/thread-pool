#pragma once

#include <stdexcept>
#include <thread>
#include <vector>
#include <functional>
#include <future>
#include <utility>
#include <type_traits>
#include <memory>

#include "thread_safe_queue.hpp"


class ThreadPool {
public:
    explicit ThreadPool(std::size_t num_threads) {
        if (num_threads == 0) throw std::invalid_argument("ThreadPool 需要至少 1 个线程"); 
        tasks_ = std::make_shared<ThreadSafeQueue<std::function<void()>>> ();
        try{
            for(std::size_t i = 0; i < num_threads; i++) {
                workers_.emplace_back([tasks = tasks_](){
                    for (;;) {
                        // 在重新获取队列锁之前释放任务，捕获对象的析构可能再次提交。
                        std::function<void()> task;
                        if (!tasks->wait_and_pop(task)) break;
                        task();
                    }
                });
            }
        } catch(...) {
            tasks_->close();
            for(auto& x : workers_) {
                if(x.joinable()) x.join();
            }
            throw;
        }
        
    }

    ~ThreadPool() { stop(); }

    void stop() {                       // 幂等：重复调用安全
        tasks_->close();                 // 唤醒所有 worker，并拒绝后续任务
        for (auto& t : workers_) {
            if (!t.joinable()) continue;
            if (t.get_id() == std::this_thread::get_id()) {
                t.detach();
                continue;
            }  else {
                t.join();
            }
        }
    }

    template<typename F>
        auto submit(F&& func) {     //F&&被称为转发引用，如果传入左值那么func就是左值，传入右值func就是右值
            using ReturnType = std::invoke_result_t<F>; //为什么不是invoke_result_t<func> -> invoke_result_t需要传入一个类型而func是变量 -> 传入decltype(func)是可以的

            auto task = std::make_shared<std::packaged_task<ReturnType()>>(std::forward<F>(func));

            auto result = task->get_future();

            auto wrapper = [task]() mutable { (*task)(); };

            if(!tasks_->try_push(std::move(wrapper)))  {throw std::runtime_error("ThreadPool 已关闭，任务未提交");}

            return result;
        }


    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

private:
    std::shared_ptr<ThreadSafeQueue<std::function<void()>>> tasks_;

    std::vector<std::thread> workers_;
};