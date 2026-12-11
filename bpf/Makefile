# bpf/ 的构建：只在 Linux 上跑，macOS 不参与。
#   make          生成 vmlinux.h（如缺）→ .bpf.o → skeleton → loader
#   sudo ./loader/robo_loader
CC      ?= cc
CLANG   ?= clang
ARCH    := $(shell uname -m | sed 's/x86_64/x86/;s/aarch64/arm64/')
TRIPLET := $(shell uname -m)-linux-gnu

BPF_CFLAGS := -O2 -g -target bpf -D__TARGET_ARCH_$(ARCH) -I. -I/usr/include/$(TRIPLET)
USER_CFLAGS := -O2 -g -Wall -Wextra -I.

.PHONY: all clean run

all: loader/robo_loader

vmlinux.h:
	bpftool btf dump file /sys/kernel/btf/vmlinux format c > $@

robo_causal.bpf.o: robo_causal.bpf.c vmlinux.h
	$(CLANG) $(BPF_CFLAGS) -c $< -o $@

robo_causal.skel.h: robo_causal.bpf.o
	bpftool gen skeleton $< > $@

loader/robo_loader: loader/robo_loader.c robo_causal.skel.h
	$(CC) $(USER_CFLAGS) -o $@ $< -lbpf -lelf -lz

run: loader/robo_loader
	sudo ./loader/robo_loader

clean:
	rm -f loader/robo_loader robo_causal.bpf.o robo_causal.skel.h
