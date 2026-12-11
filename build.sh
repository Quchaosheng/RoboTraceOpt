#!/usr/bin/env bash
# 只用 clang++ 直编：本机无 cmake，CMakeLists.txt 仅供 CI/Linux 使用。
set -euo pipefail
cd "$(dirname "$0")"

CXX=${CXX:-/usr/bin/clang++}
if ! command -v "$CXX" >/dev/null 2>&1; then
    echo "找不到 $CXX。macOS 自带 clang；Ubuntu 上装：sudo apt-get install -y clang" >&2
    echo "（也可以用 CXX=g++ ./build.sh，但 g++ 的告警集合与 clang 不同，-Werror 可能多报）" >&2
    exit 1
fi
FLAGS=(-std=c++20 -O2 -Wall -Wextra -Werror -Iinclude)

mkdir -p build

"$CXX" "${FLAGS[@]}" tests/test_all.cpp  -o build/test_all
"$CXX" "${FLAGS[@]}" src/rtopt_cli.cpp   -o build/rtopt_cli
"$CXX" "${FLAGS[@]}" src/chaos_bench.cpp -o build/chaos_bench -pthread

./build/test_all