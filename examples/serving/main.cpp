#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <thread>
#include <utility>
#include <vector>

#include "batch_scheduler.hpp"
#include "cuda_mlp.hpp"

namespace {

std::vector<float> make_input(uint32_t seed) {
    std::vector<float> v(mlp::kInput);
    uint32_t s = seed * 2654435761u + 12345u;
    for (float& x : v) {
        s = s * 1664525u + 1013904223u;
        x = (static_cast<float>(s >> 8) / 16777216.0f) * 2.0f - 1.0f;
    }
    return v;
}

double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const double idx = p * static_cast<double>(v.size() - 1);
    const auto lo = static_cast<std::size_t>(idx);
    const auto hi = std::min(v.size() - 1, lo + 1);
    return v[lo] + (v[hi] - v[lo]) * (idx - static_cast<double>(lo));
}

bool check_correctness(CudaMlp& model) {
    bool ok = true;
    for (int b : {1, 8, 32, 64}) {
        if (b > model.max_batch()) continue;

        std::vector<float> in(static_cast<std::size_t>(b) * mlp::kInput);
        for (int i = 0; i < b; ++i) {
            const auto v = make_input(1234u + static_cast<uint32_t>(i));
            std::copy(v.begin(), v.end(), in.begin() + static_cast<std::size_t>(i) * mlp::kInput);
        }

        std::vector<float> gpu(static_cast<std::size_t>(b) * mlp::kOutput);
        std::vector<float> cpu(static_cast<std::size_t>(b) * mlp::kOutput);
        model.infer(in.data(), b, gpu.data());
        model.reference(in.data(), b, cpu.data());

        double max_diff = 0.0;
        for (std::size_t i = 0; i < gpu.size(); ++i) {
            max_diff = std::max(max_diff, std::abs(static_cast<double>(gpu[i]) - cpu[i]));
        }
        std::printf("correctness batch=%d max_abs_diff=%.3e\n", b, max_diff);
        if (max_diff > 1e-3) ok = false;
    }
    return ok;
}

struct Case {
    int delay_us;
    int max_batch;
};

void run_case(CudaMlp& model, Case c, int clients, int requests_per_client) {
    InferenceEngine::Config cfg;
    cfg.max_batch = c.max_batch;
    cfg.max_delay = std::chrono::microseconds(c.delay_us);
    cfg.workers = 4;

    InferenceEngine engine(model, cfg);

    // 预热：CUDA 上下文、线程池、调度线程
    for (int i = 0; i < 100; ++i) {
        engine.infer(make_input(static_cast<uint32_t>(i))).get();
    }

    // 预生成每个客户端的输入，不计入耗时
    std::vector<std::vector<std::vector<float>>> inputs(
        static_cast<std::size_t>(clients),
        std::vector<std::vector<float>>(static_cast<std::size_t>(requests_per_client)));
    for (int c = 0; c < clients; ++c) {
        for (int r = 0; r < requests_per_client; ++r) {
            inputs[static_cast<std::size_t>(c)][static_cast<std::size_t>(r)] =
                make_input(static_cast<uint32_t>(c) * 100003u + static_cast<uint32_t>(r));
        }
    }

    std::vector<std::vector<double>> latencies(static_cast<std::size_t>(clients));
    std::vector<std::thread> threads;

    const auto t0 = std::chrono::steady_clock::now();
    for (int c = 0; c < clients; ++c) {
        threads.emplace_back([&, c] {
            auto& lat = latencies[static_cast<std::size_t>(c)];
            lat.reserve(static_cast<std::size_t>(requests_per_client));
            auto& my_inputs = inputs[static_cast<std::size_t>(c)];
            for (int r = 0; r < requests_per_client; ++r) {
                const auto s = std::chrono::steady_clock::now();
                auto out = engine.infer(std::move(my_inputs[static_cast<std::size_t>(r)])).get();
                const auto e = std::chrono::steady_clock::now();
                (void)out;
                lat.push_back(std::chrono::duration<double, std::micro>(e - s).count());
            }
        });
    }
    for (auto& t : threads) t.join();
    const auto t1 = std::chrono::steady_clock::now();

    const double wall = std::chrono::duration<double>(t1 - t0).count();
    std::vector<double> all;
    all.reserve(static_cast<std::size_t>(clients * requests_per_client));
    for (const auto& v : latencies) all.insert(all.end(), v.begin(), v.end());

    const double total = static_cast<double>(all.size());
    const double qps = wall > 0.0 ? total / wall : 0.0;
    const double p50 = percentile(all, 0.50);
    const double p99 = percentile(all, 0.99);

    const auto st = engine.stats();
    const double avg_batch = st.batches > 0
        ? static_cast<double>(st.requests) / static_cast<double>(st.batches)
        : 0.0;

    std::printf("%d,%d,%.0f,%.1f,%.1f,%.1f,%llu\n",
                c.delay_us, c.max_batch, qps, p50, p99, avg_batch,
                static_cast<unsigned long long>(st.max_batch_seen));
}

}  // namespace

int main() {
    try {
        CudaMlp model(64);

        if (!check_correctness(model)) {
            std::fprintf(stderr, "correctness check failed\n");
            return 1;
        }

        std::printf("\n# 场景 A：64 个并发客户端（吞吐饱和区）\n");
        std::printf("# clients=64 requests_per_client=50\n");
        std::printf("delay_us,max_batch,qps,p50_us,p99_us,avg_batch,max_batch_seen\n");

        const std::vector<Case> throughput_cases = {
            {0, 1},
            {0, 8},
            {0, 16},
            {0, 32},
            {0, 64},
            {500, 64},
            {2000, 64},
            {5000, 64},
        };
        for (const auto& c : throughput_cases) {
            run_case(model, c, 64, 50);
        }

        std::printf("\n# 场景 B：8 个并发客户端（窗口策略生效区）\n");
        std::printf("# clients=8 requests_per_client=100\n");
        std::printf("delay_us,max_batch,qps,p50_us,p99_us,avg_batch,max_batch_seen\n");

        const std::vector<Case> window_cases = {
            {0, 64},
            {500, 64},
            {1000, 64},
            {2000, 64},
            {5000, 64},
            {10000, 64},
        };
        for (const auto& c : window_cases) {
            run_case(model, c, 8, 100);
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
    return 0;
}
