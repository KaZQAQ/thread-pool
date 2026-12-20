#include "cuda_mlp.hpp"

#include <cstring>
#include <cstdint>
#include <stdexcept>
#include <string>

namespace {

void check_cuda(cudaError_t err, const char* what) {
    if (err != cudaSuccess) {
        throw std::runtime_error(std::string(what) + ": " + cudaGetErrorString(err));
    }
}

uint32_t next_rand(uint32_t& s) {
    s = s * 1664525u + 1013904223u;
    return s;
}

float rand_weight(uint32_t& s) {
    // [-0.1, 0.1]
    return (static_cast<float>(next_rand(s) >> 8) / 16777216.0f - 0.5f) * 0.2f;
}

template <bool kRelu>
__global__ void matmul_kernel(const float* __restrict__ x,
                              const float* __restrict__ w,
                              const float* __restrict__ b,
                              float* __restrict__ out,
                              int batch, int in_dim, int out_dim) {
    const int idx = static_cast<int>(blockIdx.x) * static_cast<int>(blockDim.x) + static_cast<int>(threadIdx.x);
    const int total = batch * out_dim;
    if (idx >= total) return;

    const int n = idx / out_dim;
    const int o = idx % out_dim;

    float acc = b[o];
    const float* xr = x + static_cast<std::size_t>(n) * in_dim;
    for (int k = 0; k < in_dim; ++k) {
        acc += xr[k] * w[static_cast<std::size_t>(k) * out_dim + o];
    }
    if constexpr (kRelu) {
        acc = acc > 0.0f ? acc : 0.0f;
    }
    out[idx] = acc;
}

}  // namespace

namespace mlp {

void init_weights(std::vector<float>& w1, std::vector<float>& b1,
                  std::vector<float>& w2, std::vector<float>& b2) {
    uint32_t seed = 12345u;
    w1.resize(static_cast<std::size_t>(kInput) * kHidden);
    b1.resize(kHidden);
    w2.resize(static_cast<std::size_t>(kHidden) * kOutput);
    b2.resize(kOutput);

    for (auto& v : w1) v = rand_weight(seed);
    for (auto& v : b1) v = rand_weight(seed) * 0.1f;
    for (auto& v : w2) v = rand_weight(seed);
    for (auto& v : b2) v = rand_weight(seed) * 0.1f;
}

void cpu_forward(const std::vector<float>& w1, const std::vector<float>& b1,
                 const std::vector<float>& w2, const std::vector<float>& b2,
                 const float* input, int batch, float* output) {
    std::vector<float> hidden(static_cast<std::size_t>(batch) * kHidden);

    for (int n = 0; n < batch; ++n) {
        for (int h = 0; h < kHidden; ++h) {
            float acc = b1[h];
            for (int k = 0; k < kInput; ++k) {
                acc += input[static_cast<std::size_t>(n) * kInput + k] *
                       w1[static_cast<std::size_t>(k) * kHidden + h];
            }
            hidden[static_cast<std::size_t>(n) * kHidden + h] = acc > 0.0f ? acc : 0.0f;
        }
    }

    for (int n = 0; n < batch; ++n) {
        for (int o = 0; o < kOutput; ++o) {
            float acc = b2[o];
            for (int h = 0; h < kHidden; ++h) {
                acc += hidden[static_cast<std::size_t>(n) * kHidden + h] *
                       w2[static_cast<std::size_t>(h) * kOutput + o];
            }
            output[static_cast<std::size_t>(n) * kOutput + o] = acc;
        }
    }
}

}  // namespace mlp

CudaMlp::CudaMlp(int max_batch) : max_batch_(max_batch) {
    if (max_batch <= 0) {
        throw std::invalid_argument("CudaMlp: max_batch must be positive");
    }

    mlp::init_weights(w1_, b1_, w2_, b2_);

    check_cuda(cudaStreamCreate(&stream_), "cudaStreamCreate");
    check_cuda(cudaMalloc(reinterpret_cast<void**>(&d_x_),
                          sizeof(float) * static_cast<std::size_t>(max_batch_) * mlp::kInput),
               "cudaMalloc d_x");
    check_cuda(cudaMalloc(reinterpret_cast<void**>(&d_h_),
                          sizeof(float) * static_cast<std::size_t>(max_batch_) * mlp::kHidden),
               "cudaMalloc d_h");
    check_cuda(cudaMalloc(reinterpret_cast<void**>(&d_y_),
                          sizeof(float) * static_cast<std::size_t>(max_batch_) * mlp::kOutput),
               "cudaMalloc d_y");
    check_cuda(cudaMalloc(reinterpret_cast<void**>(&d_w1_), sizeof(float) * w1_.size()), "cudaMalloc d_w1");
    check_cuda(cudaMalloc(reinterpret_cast<void**>(&d_b1_), sizeof(float) * b1_.size()), "cudaMalloc d_b1");
    check_cuda(cudaMalloc(reinterpret_cast<void**>(&d_w2_), sizeof(float) * w2_.size()), "cudaMalloc d_w2");
    check_cuda(cudaMalloc(reinterpret_cast<void**>(&d_b2_), sizeof(float) * b2_.size()), "cudaMalloc d_b2");

    check_cuda(cudaMallocHost(reinterpret_cast<void**>(&h_x_),
                              sizeof(float) * static_cast<std::size_t>(max_batch_) * mlp::kInput),
               "cudaMallocHost h_x");
    check_cuda(cudaMallocHost(reinterpret_cast<void**>(&h_y_),
                              sizeof(float) * static_cast<std::size_t>(max_batch_) * mlp::kOutput),
               "cudaMallocHost h_y");

    check_cuda(cudaMemcpyAsync(d_w1_, w1_.data(), sizeof(float) * w1_.size(),
                               cudaMemcpyHostToDevice, stream_), "copy w1");
    check_cuda(cudaMemcpyAsync(d_b1_, b1_.data(), sizeof(float) * b1_.size(),
                               cudaMemcpyHostToDevice, stream_), "copy b1");
    check_cuda(cudaMemcpyAsync(d_w2_, w2_.data(), sizeof(float) * w2_.size(),
                               cudaMemcpyHostToDevice, stream_), "copy w2");
    check_cuda(cudaMemcpyAsync(d_b2_, b2_.data(), sizeof(float) * b2_.size(),
                               cudaMemcpyHostToDevice, stream_), "copy b2");
    check_cuda(cudaStreamSynchronize(stream_), "sync after weight copy");
}

CudaMlp::~CudaMlp() {
    if (stream_) cudaStreamSynchronize(stream_);
    if (d_x_) cudaFree(d_x_);
    if (d_h_) cudaFree(d_h_);
    if (d_y_) cudaFree(d_y_);
    if (d_w1_) cudaFree(d_w1_);
    if (d_b1_) cudaFree(d_b1_);
    if (d_w2_) cudaFree(d_w2_);
    if (d_b2_) cudaFree(d_b2_);
    if (h_x_) cudaFreeHost(h_x_);
    if (h_y_) cudaFreeHost(h_y_);
    if (stream_) cudaStreamDestroy(stream_);
}

void CudaMlp::infer(const float* host_input, int batch, float* host_output) {
    if (batch <= 0 || batch > max_batch_) {
        throw std::invalid_argument("CudaMlp::infer: batch out of range");
    }

    const std::size_t in_bytes = sizeof(float) * static_cast<std::size_t>(batch) * mlp::kInput;
    const std::size_t out_bytes = sizeof(float) * static_cast<std::size_t>(batch) * mlp::kOutput;

    std::memcpy(h_x_, host_input, in_bytes);
    check_cuda(cudaMemcpyAsync(d_x_, h_x_, in_bytes, cudaMemcpyHostToDevice, stream_), "H2D");

    const int total1 = batch * mlp::kHidden;
    matmul_kernel<true><<<(total1 + 255) / 256, 256, 0, stream_>>>(
        d_x_, d_w1_, d_b1_, d_h_, batch, mlp::kInput, mlp::kHidden);

    const int total2 = batch * mlp::kOutput;
    matmul_kernel<false><<<(total2 + 255) / 256, 256, 0, stream_>>>(
        d_h_, d_w2_, d_b2_, d_y_, batch, mlp::kHidden, mlp::kOutput);

    check_cuda(cudaGetLastError(), "kernel launch");
    check_cuda(cudaMemcpyAsync(h_y_, d_y_, out_bytes, cudaMemcpyDeviceToHost, stream_), "D2H");
    check_cuda(cudaStreamSynchronize(stream_), "stream sync");

    std::memcpy(host_output, h_y_, out_bytes);
}

void CudaMlp::reference(const float* input, int batch, float* output) const {
    mlp::cpu_forward(w1_, b1_, w2_, b2_, input, batch, output);
}
