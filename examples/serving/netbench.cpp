#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <thread>
#include <utility>
#include <vector>

#include "tcp_server.hpp"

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

int connect_loopback(int port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    const int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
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
    tcp::TcpServingServer server(engine, 0, static_cast<std::size_t>(clients) + 8);
    server.start();

    // 预热：单连接 50 次请求
    {
        const int fd = connect_loopback(server.port());
        if (fd < 0) throw std::runtime_error("warmup connect failed");
        std::vector<float> out;
        for (int i = 0; i < 50; ++i) {
            const auto in = make_input(static_cast<uint32_t>(i));
            if (!tcp::send_frame(fd, in.data(), tcp::kRequestBytes) ||
                !tcp::recv_frame(fd, out, tcp::kResponseBytes)) {
                ::close(fd);
                throw std::runtime_error("warmup request failed");
            }
        }
        ::close(fd);
    }

    // 预生成输入，不计入耗时
    std::vector<std::vector<std::vector<float>>> inputs(
        static_cast<std::size_t>(clients),
        std::vector<std::vector<float>>(static_cast<std::size_t>(requests_per_client)));
    for (int cl = 0; cl < clients; ++cl) {
        for (int r = 0; r < requests_per_client; ++r) {
            inputs[static_cast<std::size_t>(cl)][static_cast<std::size_t>(r)] =
                make_input(static_cast<uint32_t>(cl) * 100003u + static_cast<uint32_t>(r));
        }
    }

    std::vector<std::vector<double>> latencies(static_cast<std::size_t>(clients));
    std::vector<std::thread> threads;

    const auto t0 = std::chrono::steady_clock::now();
    for (int cl = 0; cl < clients; ++cl) {
        threads.emplace_back([&, cl] {
            auto& lat = latencies[static_cast<std::size_t>(cl)];
            lat.reserve(static_cast<std::size_t>(requests_per_client));

            const int fd = connect_loopback(server.port());
            std::vector<float> out;
            if (fd >= 0) {
                auto& my = inputs[static_cast<std::size_t>(cl)];
                for (int r = 0; r < requests_per_client; ++r) {
                    const auto s = std::chrono::steady_clock::now();
                    const bool ok = tcp::send_frame(fd, my[static_cast<std::size_t>(r)].data(),
                                                    tcp::kRequestBytes) &&
                                    tcp::recv_frame(fd, out, tcp::kResponseBytes);
                    const auto e = std::chrono::steady_clock::now();
                    if (!ok) break;
                    lat.push_back(std::chrono::duration<double, std::micro>(e - s).count());
                }
                ::close(fd);
            }
        });
    }
    for (auto& t : threads) t.join();
    const auto t1 = std::chrono::steady_clock::now();

    server.stop();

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

    std::printf("%d,%d,%.0f,%.1f,%.1f,%.1f,%llu,%.0f\n",
                c.delay_us, c.max_batch, qps, p50, p99, avg_batch,
                static_cast<unsigned long long>(st.max_batch_seen), total);
}

}  // namespace

int main() {
    constexpr int kClients = 64;
    constexpr int kRequestsPerClient = 50;

    try {
        CudaMlp model(64);

        std::printf("# TCP loopback (127.0.0.1), clients=%d, requests_per_client=%d\n",
                    kClients, kRequestsPerClient);
        std::printf("delay_us,max_batch,qps,p50_us,p99_us,avg_batch,max_batch_seen,completed\n");

        const std::vector<Case> cases = {
            {0, 1},
            {0, 64},
            {500, 64},
            {2000, 64},
            {5000, 64},
            {2000, 8},
            {2000, 16},
            {2000, 32},
        };

        for (const auto& c : cases) {
            run_case(model, c, kClients, kRequestsPerClient);
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
    return 0;
}
