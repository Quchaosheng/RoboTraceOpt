#!/usr/bin/env bash
# 无 root 构建 libbpf 到仓库内 third_party/（不入库），不污染系统。
# 用法：./setup_libbpf.sh          # 默认 v1.3.0，与 Ubuntu 24.04 的 libbpf1 运行库一致
#       LIBBPF_VERSION=1.4.0 ./setup_libbpf.sh
# 依赖：make / cc / libelf-dev / zlib1g-dev / curl / tar；网络可用。
set -euo pipefail
# 仓库根目录（third_party/ 放在仓库根，bpf/ 与 tools/ 共用；已加入 .gitignore）
cd "$(dirname "$0")/.."

VER=${LIBBPF_VERSION:-1.3.0}
URL=${LIBBPF_URL:-https://github.com/libbpf/libbpf/archive/refs/tags/v${VER}.tar.gz}
ROOT="third_party/libbpf-${VER}"
TARBALL="third_party/libbpf-v${VER}.tar.gz"
PREFIX=third_party/libbpf-prefix

if [ -f /usr/include/bpf/bpf_helpers.h ] && [ "${FORCE_LOCAL:-0}" != "1" ]; then
    echo "系统已装 libbpf 头文件（/usr/include/bpf），无需本地构建；FORCE_LOCAL=1 可强制。"
    exit 0
fi

for f in /usr/include/libelf.h /usr/include/zlib.h; do
    if [ ! -f "$f" ]; then
        echo "缺少依赖：$f。Ubuntu 上装 libelf-dev zlib1g-dev（或手工下载源码并改 LIBBPF_* 变量）。" >&2
        exit 1
    fi
done
command -v make >/dev/null || { echo "缺少 make" >&2; exit 1; }
command -v curl >/dev/null || { echo "缺少 curl（也可手工把 tarball 放到 $TARBALL）" >&2; exit 1; }

mkdir -p third_party
if [ ! -f "$ROOT/src/libbpf.a" ]; then
    if [ ! -f "$TARBALL" ]; then
        echo "下载 libbpf v${VER} → $TARBALL"
        curl -fsSL --retry 3 --max-time 120 -o "$TARBALL" "$URL"
    fi
    tar xzf "$TARBALL" -C third_party
    echo "构建 libbpf v${VER}（静态库，3~10 秒）"
    make -C "$ROOT/src" -j"$(nproc)" >/dev/null
fi

mkdir -p "$PREFIX/include/bpf" "$PREFIX/lib"
# libbpf 的头文件按 <bpf/xxx.h> 组织；打包成与 /usr/include 相同的布局。
cp "$ROOT"/src/*.h "$PREFIX/include/bpf/"
cp "$ROOT/src/libbpf.a" "$PREFIX/lib/"
cp -a "$ROOT"/src/libbpf.so* "$PREFIX/lib/" 2>/dev/null || true
echo "libbpf v${VER} 已就绪：$PREFIX（include/bpf + lib/libbpf.a）"
