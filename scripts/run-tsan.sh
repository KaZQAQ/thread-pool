#!/usr/bin/env bash
set -euo pipefail

# Ubuntu 24.04 默认 vm.mmap_rnd_bits=32，TSan 处理不了这么高的 ASLR 熵。
# 必须对 build 和 test 都关闭 ASLR：
#   - build 阶段：gtest_discover_tests 会执行测试二进制来枚举用例
#   - test  阶段：测试二进制本身
setarch "$(uname -m)" -R cmake --build --preset tsan "$@"
setarch "$(uname -m)" -R ctest --preset tsan