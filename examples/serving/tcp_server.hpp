#pragma once

// 极简 TCP 推理协议（回环测试用，非生产级）：
//   request  : uint32 length(= 784 * 4), 紧接着 784 个 float32
//   response : uint32 length(= 10  * 4), 紧接着 10  个 float32（softmax 概率）
// 主机字节序（x86_64 小端），没有校验和 / 版本协商 / 压缩。

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "batch_scheduler.hpp"
#include "cuda_mlp.hpp"

namespace tcp {

constexpr std::uint32_t kRequestBytes = mlp::kInput * sizeof(float);
constexpr std::uint32_t kResponseBytes = mlp::kOutput * sizeof(float);

inline bool send_all(int fd, const void* data, std::size_t len) {
    const auto* p = static_cast<const char*>(data);
    std::size_t sent = 0;
    while (sent < len) {
        const ssize_t n = ::send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

inline bool recv_all(int fd, void* data, std::size_t len) {
    auto* p = static_cast<char*>(data);
    std::size_t got = 0;
    while (got < len) {
        const ssize_t n = ::recv(fd, p + got, len - got, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        got += static_cast<std::size_t>(n);
    }
    return true;
}

// 发送一帧：[len][payload]
// 合并成一次 send：避免小包被 Nagle 延迟（配合 TCP_NODELAY 更稳）
inline bool send_frame(int fd, const void* payload, std::uint32_t len) {
    std::vector<char> buf(sizeof(len) + len);
    std::memcpy(buf.data(), &len, sizeof(len));
    std::memcpy(buf.data() + sizeof(len), payload, len);
    return send_all(fd, buf.data(), buf.size());
}

// 接收一帧并校验长度（长度不符则视为协议错误，返回 false）
inline bool recv_frame(int fd, std::vector<float>& out, std::uint32_t expected_len) {
    std::uint32_t len = 0;
    if (!recv_all(fd, &len, sizeof(len))) return false;
    if (len != expected_len) return false;
    out.resize(len / sizeof(float));
    return recv_all(fd, out.data(), len);
}

class TcpServingServer {
public:
    TcpServingServer(InferenceEngine& engine, int port, std::size_t max_connections)
        : engine_(engine), pool_(max_connections), port_(port) {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd_ < 0) {
            throw std::runtime_error(std::string("socket: ") + std::strerror(errno));
        }

        const int one = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<std::uint16_t>(port));

        if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            const std::string err = std::strerror(errno);
            ::close(listen_fd_);
            listen_fd_ = -1;
            throw std::runtime_error("bind: " + err);
        }

        if (::listen(listen_fd_, 128) < 0) {
            const std::string err = std::strerror(errno);
            ::close(listen_fd_);
            listen_fd_ = -1;
            throw std::runtime_error("listen: " + err);
        }

        // port == 0 时由内核分配，读出实际端口
        socklen_t alen = sizeof(addr);
        if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &alen) == 0) {
            port_ = ntohs(addr.sin_port);
        }
    }

    ~TcpServingServer() { stop(); }

    TcpServingServer(const TcpServingServer&) = delete;
    TcpServingServer& operator=(const TcpServingServer&) = delete;

    int port() const { return port_; }

    void start() {
        if (!accept_thread_.joinable()) {
            accept_thread_ = std::thread([this] { accept_loop(); });
        }
    }

    void stop() {
        if (stopped_.exchange(true)) return;

        if (listen_fd_ >= 0) {
            ::shutdown(listen_fd_, SHUT_RDWR);   // 唤醒阻塞在 accept 的线程
        }
        if (accept_thread_.joinable()) {
            accept_thread_.join();
        }
        if (listen_fd_ >= 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
        }

        // 关闭已建立的客户端连接，唤醒阻塞在 recv 上的处理线程
        {
            std::lock_guard<std::mutex> lk(clients_mutex_);
            for (int fd : clients_) {
                ::shutdown(fd, SHUT_RDWR);
            }
        }

        pool_.stop();   // 等待所有连接处理任务排空
    }

private:
    void accept_loop() {
        for (;;) {
            const int fd = ::accept(listen_fd_, nullptr, nullptr);
            if (fd < 0) break;   // 监听 socket 已关闭

            const int one = 1;
            ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

            {
                std::lock_guard<std::mutex> lk(clients_mutex_);
                clients_.insert(fd);
            }

            try {
                pool_.submit([this, fd] { serve_connection(fd); });
            } catch (...) {
                remove_client(fd);
                ::close(fd);
                break;
            }
        }
    }

    void remove_client(int fd) {
        std::lock_guard<std::mutex> lk(clients_mutex_);
        clients_.erase(fd);
    }

    void serve_connection(int fd) {
        for (;;) {
            std::vector<float> input;
            if (!recv_frame(fd, input, kRequestBytes)) break;

            std::vector<float> output;
            try {
                output = engine_.infer(std::move(input)).get();
            } catch (...) {
                break;
            }

            if (!send_frame(fd, output.data(), kResponseBytes)) break;
        }

        remove_client(fd);
        ::close(fd);
    }

    InferenceEngine& engine_;
    ThreadPool pool_;
    std::mutex clients_mutex_;
    std::unordered_set<int> clients_;
    int listen_fd_ = -1;
    int port_ = 0;
    std::thread accept_thread_;
    std::atomic<bool> stopped_{false};
};

}  // namespace tcp
