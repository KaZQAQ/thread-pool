#pragma once

#include <cstddef>
#include <vector>

#include <cuda_runtime.h>

namespace mlp {

constexpr int kInput = 784;
constexpr int kHidden = 256;
constexpr int kOutput = 10;

// 确定性初始化权重（GPU 与 CPU 参考实现共用）
void init_weights(std::vector<float>& w1, std::vector<float>& b1,
                  std::vector<float>& w2, std::vector<float>& b2);

// 与 GPU 实现等价的 CPU 参考前向（用于正确性校验）
void cpu_forward(const std::vector<float>& w1, const std::vector<float>& b1,
                 const std::vector<float>& w2, const std::vector<float>& b2,
                 const float* input, int batch, float* output);

}  // namespace mlp

// 两层 MLP：784 -> 256(ReLU) -> 10
class CudaMlp {
public:
    explicit CudaMlp(int max_batch = 64);
    ~CudaMlp();

    CudaMlp(const CudaMlp&) = delete;
    CudaMlp& operator=(const CudaMlp&) = delete;

    int max_batch() const { return max_batch_; }

    // host_input: [batch, 784]，host_output: [batch, 10]
    void infer(const float* host_input, int batch, float* host_output);

    // CPU 参考实现（同样使用本实例的权重）
    void reference(const float* input, int batch, float* output) const;

private:
    int max_batch_;
    cudaStream_t stream_{};
    float* d_x_{};
    float* d_h_{};
    float* d_y_{};
    float* d_w1_{};
    float* d_b1_{};
    float* d_w2_{};
    float* d_b2_{};
    float* h_x_{};
    float* h_y_{};
    std::vector<float> w1_, b1_, w2_, b2_;
};
