// SPDX-License-Identifier: MIT
// 用户态 loader：加载 robo_causal.bpf.o 生成的 skeleton，消费 ringbuf 并按 kind 计数。
// 只在 Linux 上编（需要 libbpf + vmlinux.h），本机 macOS 不参与构建。
//
// 编译：在 bpf/ 目录下 make（见同目录 Makefile）
// 运行：sudo ./loader/robo_loader        # Ctrl-C 退出并打印统计
#include <bpf/libbpf.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "robo_causal.skel.h"

// 与 robo_causal.bpf.c 的 struct robo_event 必须逐字节一致（24 字节）
struct robo_event {
    uint64_t mono_ns;
    uint32_t pid;
    uint32_t cpu;
    uint32_t kind;
    uint32_t frame_hint;
};

static volatile sig_atomic_t g_stop;
static void on_sigint(int) { g_stop = 1; }

struct stats {
    unsigned long long count[5];
    unsigned long long printed[5];
    unsigned long long drops;
};

// ringbuf 满时内核侧累加在 per-cpu 数组里，退出前汇总。
static unsigned long long read_drops(struct robo_causal_bpf *skel) {
    const int ncpu = libbpf_num_possible_cpus();
    if (ncpu <= 0) return 0;
    uint64_t *vals = (uint64_t *)calloc((size_t)ncpu, sizeof(uint64_t));
    if (vals == NULL) return 0;
    __u32 key = 0;
    unsigned long long total = 0;
    if (bpf_map__lookup_elem(skel->maps.robo_drops, &key, sizeof(key), vals,
                             (uint32_t)(ncpu * (int)sizeof(uint64_t))) == 0) {
        for (int i = 0; i < ncpu; ++i) total += vals[i];
    }
    free(vals);
    return total;
}

static int on_event(void *ctx, void *data, size_t len) {
    if (len < sizeof(struct robo_event)) return 0;
    const struct robo_event *e = (const struct robo_event *)data;
    struct stats *s = (struct stats *)ctx;
    if (e->kind == 0 || e->kind > 4) return 0;

    s->count[e->kind]++;
    if (s->printed[e->kind] < 3) {  // 每类只打前 3 条，别把终端刷爆
        s->printed[e->kind]++;
        printf("kind=%u pid=%u cpu=%u hint=%u mono_ns=%llu\n", e->kind, e->pid, e->cpu, e->frame_hint,
               (unsigned long long)e->mono_ns);
    }
    return 0;
}

int main(void) {
    struct robo_causal_bpf *skel = robo_causal_bpf__open_and_load();
    if (skel == NULL) {
        fprintf(stderr, "load 失败：%s（root 权限？内核有 BTF？）\n", strerror(errno));
        return 1;
    }
    if (robo_causal_bpf__attach(skel) != 0) {
        fprintf(stderr, "attach 失败：%s（can_send 是 kprobe，内核签名变了就挂不上）\n", strerror(errno));
        robo_causal_bpf__destroy(skel);
        return 1;
    }

    struct stats s = {0};
    struct ring_buffer *rb = ring_buffer__new(bpf_map__fd(skel->maps.robo_events), on_event, &s, NULL);
    if (rb == NULL) {
        fprintf(stderr, "ring_buffer__new 失败\n");
        robo_causal_bpf__destroy(skel);
        return 1;
    }

    signal(SIGINT, on_sigint);
    signal(SIGTERM, on_sigint);
    printf("采集中… Ctrl-C 停止\n");

    while (!g_stop) {
        const int n = ring_buffer__poll(rb, 100 /* ms */);
        if (n < 0 && n != -EINTR) {
            fprintf(stderr, "ring_buffer__poll 失败：%d\n", n);
            break;
        }
        if (n == 0) continue;
    }

    printf("\n=== 统计 ===\n");
    printf("sched_switch      %llu\n", s.count[1]);
    printf("sched_wakeup      %llu\n", s.count[2]);
    printf("direct_reclaim    %llu\n", s.count[3]);
    printf("can_send          %llu\n", s.count[4]);
    s.drops = read_drops(skel);
    printf("ringbuf 丢包      %llu  <- 非 0 时门禁必须判 InsufficientEvidence\n", s.drops);

    ring_buffer__free(rb);
    robo_causal_bpf__destroy(skel);
    return 0;
}
