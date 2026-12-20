#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "cuda_mlp.hpp"
#include "thread_pool.hpp"

// 动态批处理推理引擎：
//
//   client ──infer(raw)──► ThreadPool（预处理：归一化）
//                              │ 入队
//                              ▼
//                      BatchScheduler（攒批：max_batch / max_delay）
//                              │
//                              ▼
//                      CudaMlp（GPU 前向）
//                              │
//                              ▼
//                      ThreadPool（后处理：softmax）──► future 就绪
//
// 线程池负责请求的 CPU 预处理 / 后处理，GPU 由调度线程串行驱动。
class InferenceEngine {
public:
    struct Config {
        int max_batch = 64;
        std::chrono::microseconds max_delay{2000};
        std::size_t workers = 4;   // 预处理 / 后处理线程池大小
    };

    struct Stats {
        std::uint64_t batches = 0;
        std::uint64_t requests = 0;
        std::uint64_t max_batch_seen = 0;
    };

    InferenceEngine(CudaMlp& model, Config cfg)
        : model_(model), cfg_(cfg), pool_(std::max<std::size_t>(cfg.workers, 1)),
          scheduler_([this] { scheduler_loop(); }) {}

    ~InferenceEngine() {
        {
            std::lock_guard<std::mutex> lk(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        if (scheduler_.joinable()) scheduler_.join();
        pool_.stop();   // 排空剩余的后处理任务
    }

    InferenceEngine(const InferenceEngine&) = delete;
    InferenceEngine& operator=(const InferenceEngine&) = delete;

    std::future<std::vector<float>> infer(std::vector<float> raw) {
        if (raw.size() != static_cast<std::size_t>(mlp::kInput)) {
            throw std::invalid_argument("InferenceEngine::infer: input must have 784 elements");
        }

        auto promise = std::make_shared<std::promise<std::vector<float>>>();
        auto future = promise->get_future();

        try {
            pool_.submit([this, raw = std::move(raw), promise]() mutable {
                try {
                    // 预处理：归一化（真实系统中这里是 tokenize / 特征归一化）
                    for (float& v : raw) {
                        v = (v - kMean) / kStd;
                    }

                    Request req;
                    req.input = std::move(raw);
                    req.promise = promise;
                    req.enqueued = std::chrono::steady_clock::now();

                    {
                        std::lock_guard<std::mutex> lk(mutex_);
                        if (stop_) {
                            promise->set_exception(std::make_exception_ptr(
                                std::runtime_error("InferenceEngine stopped")));
                            return;
                        }
                        queue_.push_back(std::move(req));
                    }
                    cv_.notify_one();
                } catch (...) {
                    try {
                        promise->set_exception(std::current_exception());
                    } catch (...) {
                    }
                }
            });
        } catch (...) {
            try {
                promise->set_exception(std::current_exception());
            } catch (...) {
            }
        }
        return future;
    }

    Stats stats() const {
        std::lock_guard<std::mutex> lk(stats_mutex_);
        return stats_;
    }

    const Config& config() const { return cfg_; }

private:
    struct Request {
        std::vector<float> input;
        std::shared_ptr<std::promise<std::vector<float>>> promise;
        std::chrono::steady_clock::time_point enqueued;
    };

    static constexpr float kMean = 0.5f;
    static constexpr float kStd = 0.5f;

    static void softmax(std::vector<float>& v) {
        const float mx = *std::max_element(v.begin(), v.end());
        float sum = 0.0f;
        for (float& x : v) {
            x = std::exp(x - mx);
            sum += x;
        }
        for (float& x : v) x /= sum;
    }

    void scheduler_loop() {
        for (;;) {
            std::vector<Request> batch;
            {
                std::unique_lock<std::mutex> lk(mutex_);
                cv_.wait(lk, [this] { return stop_ || !queue_.empty(); });

                if (queue_.empty()) {
                    if (stop_) return;   // 关闭且已排空
                    continue;
                }

                batch.push_back(std::move(queue_.front()));
                queue_.pop_front();

                // 窗口从第一个请求的到达时刻开始计时，而不是从此刻开始
                const auto deadline = batch.front().enqueued + cfg_.max_delay;

                while (static_cast<int>(batch.size()) < cfg_.max_batch) {
                    if (!queue_.empty()) {
                        batch.push_back(std::move(queue_.front()));
                        queue_.pop_front();
                        continue;
                    }
                    if (stop_ || cfg_.max_delay.count() <= 0) break;

                    const auto now = std::chrono::steady_clock::now();
                    if (now >= deadline) break;

                    cv_.wait_until(lk, deadline);
                }
            }   // 释放队列锁后再执行 GPU

            run_batch(batch);
        }
    }

    void run_batch(std::vector<Request>& batch) {
        const int n = static_cast<int>(batch.size());
        std::vector<float> input(static_cast<std::size_t>(n) * mlp::kInput);
        for (int i = 0; i < n; ++i) {
            std::copy(batch[static_cast<std::size_t>(i)].input.begin(),
                      batch[static_cast<std::size_t>(i)].input.end(),
                      input.begin() + static_cast<std::size_t>(i) * mlp::kInput);
        }

        std::vector<float> output(static_cast<std::size_t>(n) * mlp::kOutput);
        try {
            model_.infer(input.data(), n, output.data());
        } catch (...) {
            for (auto& r : batch) {
                try {
                    r.promise->set_exception(std::current_exception());
                } catch (...) {
                }
            }
            return;
        }

        {
            std::lock_guard<std::mutex> lk(stats_mutex_);
            ++stats_.batches;
            stats_.requests += static_cast<std::uint64_t>(n);
            stats_.max_batch_seen = std::max<std::uint64_t>(
                stats_.max_batch_seen, static_cast<std::uint64_t>(n));
        }

        for (int i = 0; i < n; ++i) {
            auto promise = batch[static_cast<std::size_t>(i)].promise;
            std::vector<float> logits(output.begin() + static_cast<std::size_t>(i) * mlp::kOutput,
                                      output.begin() + static_cast<std::size_t>(i + 1) * mlp::kOutput);

            auto finish = [promise, logits]() mutable {
                softmax(logits);
                try {
                    promise->set_value(std::move(logits));
                } catch (...) {
                }
            };

            try {
                pool_.submit(std::move(finish));   // 后处理交给线程池
            } catch (...) {
                finish();                          // 池已关闭时同步完成
            }
        }
    }

    CudaMlp& model_;
    Config cfg_;

    ThreadPool pool_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Request> queue_;
    bool stop_ = false;

    mutable std::mutex stats_mutex_;
    Stats stats_;

    std::thread scheduler_;
};
