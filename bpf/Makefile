# bpf/ 的构建：只在 Linux 上跑，macOS 不参与。
#   make              缺 vmlinux.h 时用 bpftool 生成 → robo_causal.bpf.o → skeleton → loader
#   make setup-libbpf 无 root 下载/构建 libbpf 到 ../third_party/（不污染系统）
#   make check        打印本机权限/内核能力（eBPF 加载与 PMU 是否可用）
#   make run          sudo ./loader/robo_loader（加载 eBPF 需要 root 或 CAP_BPF+CAP_PERFMON）
CC      ?= cc
CLANG   ?= clang
ARCH    := $(shell uname -m | sed 's/x86_64/x86/;s/aarch64/arm64/')

# libbpf 头文件：有系统 libbpf-dev 就用系统包；否则用 setup_libbpf.sh 生成的本地前缀。
BPF_SYS_INC := $(wildcard /usr/include/bpf/bpf_helpers.h)
ifeq ($(BPF_SYS_INC),)
  LIBBPF_PREFIX := ../third_party/libbpf-prefix
  BPF_INC       := -I$(LIBBPF_PREFIX)/include
  LIBBPF_LIBS   := $(LIBBPF_PREFIX)/lib/libbpf.a
else
  BPF_INC       :=
  LIBBPF_LIBS   := -lbpf
endif

# -Wno-missing-declarations：内核 7.x 生成的 vmlinux.h 含少量匿名前置声明，非本仓代码问题。
BPF_CFLAGS  := -O2 -g -target bpf -D__TARGET_ARCH_$(ARCH) -I. $(BPF_INC) -Wno-missing-declarations
USER_CFLAGS := -O2 -g -Wall -Wextra -Werror -I. $(BPF_INC)

.PHONY: all setup-libbpf check run clean distclean

all: loader/robo_loader

setup-libbpf:
	./setup_libbpf.sh

$(LIBBPF_PREFIX)/lib/libbpf.a:
	./setup_libbpf.sh

vmlinux.h:
	@test -r /sys/kernel/btf/vmlinux || { \
		echo "缺少可读的 /sys/kernel/btf/vmlinux：内核需 CONFIG_DEBUG_INFO_BTF=y" >&2; exit 1; }
	bpftool btf dump file /sys/kernel/btf/vmlinux format c > $@

robo_causal.bpf.o: robo_causal.bpf.c vmlinux.h $(if $(BPF_SYS_INC),,$(LIBBPF_PREFIX)/lib/libbpf.a)
	$(CLANG) $(BPF_CFLAGS) -c $< -o $@

robo_causal.skel.h: robo_causal.bpf.o
	bpftool gen skeleton $< > $@

loader/robo_loader: loader/robo_loader.c robo_causal.skel.h
	$(CC) $(USER_CFLAGS) -o $@ $< $(LIBBPF_LIBS) -lelf -lz

run: loader/robo_loader
	sudo ./loader/robo_loader

check:
	@echo "perf_event_paranoid        = $$(cat /proc/sys/kernel/perf_event_paranoid 2>/dev/null || echo '?')"
	@echo "unprivileged_bpf_disabled  = $$(cat /proc/sys/kernel/unprivileged_bpf_disabled 2>/dev/null || echo '?')"
	@echo "effective uid              = $$(id -u)（0 才可加载 eBPF / 打开 PMU）"
	@echo "kernel BTF                 = $$(test -r /sys/kernel/btf/vmlinux && echo 可读 || echo 不可读)"
	@echo "libbpf 头文件              = $$(test -f /usr/include/bpf/bpf_helpers.h && echo '系统 /usr/include/bpf' || echo '本地 third_party/libbpf-prefix（如缺先 make setup-libbpf）')"

clean:
	rm -f loader/robo_loader robo_causal.bpf.o robo_causal.skel.h

# 删除本地 libbpf 构建产物（third_party/ 全部为忽略目录，可随时重建）。
distclean: clean
	rm -rf ../third_party
