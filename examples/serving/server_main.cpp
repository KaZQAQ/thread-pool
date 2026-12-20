#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>
#include <thread>

#include "tcp_server.hpp"

namespace {
std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop.store(true); }
}  // namespace

int main(int argc, char** argv) {
    int port = 18080;
    int max_batch = 64;
    int delay_us = 2000;
    int workers = 8;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--port" && i + 1 < argc) {
            port = std::atoi(argv[++i]);
        } else if (a == "--max-batch" && i + 1 < argc) {
            max_batch = std::atoi(argv[++i]);
        } else if (a == "--max-delay-us" && i + 1 < argc) {
            delay_us = std::atoi(argv[++i]);
        } else if (a == "--workers" && i + 1 < argc) {
            workers = std::atoi(argv[++i]);
        } else {
            std::fprintf(stderr,
                         "usage: %s [--port N] [--max-batch N] [--max-delay-us N] [--workers N]\n",
                         argv[0]);
            return 2;
        }
    }

    try {
        CudaMlp model(max_batch);

        InferenceEngine::Config cfg;
        cfg.max_batch = max_batch;
        cfg.max_delay = std::chrono::microseconds(delay_us);
        cfg.workers = static_cast<std::size_t>(workers);

        InferenceEngine engine(model, cfg);
        tcp::TcpServingServer server(engine, port, 128);

        std::signal(SIGINT, on_signal);
        std::signal(SIGTERM, on_signal);
        server.start();

        std::printf("serving on 127.0.0.1:%d (max_batch=%d, max_delay=%d us)\n",
                    server.port(), max_batch, delay_us);
        std::fflush(stdout);

        while (!g_stop.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        server.stop();
        std::printf("server stopped\n");
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
    return 0;
}
