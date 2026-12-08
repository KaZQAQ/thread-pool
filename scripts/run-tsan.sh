#!/usr/bin/env bash
set -euo pipefail

# Ubuntu 24.04 默认 vm.mmap_rnd_bits=32，TSan 二进制无法启动
# （FATAL: ThreadSanitizer: unexpected memory mapping）。
#
# 用例枚举使用 DISCOVERY_MODE PRE_TEST，与测试执行一起发生在 ctest 阶段，
# 因此只需要在 ctest 外面关闭 ASLR；build 阶段不会执行测试二进制。
cmake --preset tsan
cmake --build --preset tsan "$@"
setarch "$(uname -m)" -R ctest --preset tsan