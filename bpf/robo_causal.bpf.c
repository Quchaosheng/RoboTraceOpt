// SPDX-License-Identifier: Dual BSD/GPL
// 采集端：内核侧只做"带时间戳投递到 ringbuf"，归因全部在用户态完成。
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>

#define RINGBUF_SIZE (1U << 20)

enum robo_kind {
    EV_SCHED_SWITCH = 1,
    EV_SCHED_WAKEUP = 2,
    EV_DIRECT_RECLAIM = 3,
    EV_CAN_SEND = 4,
};

struct robo_event {
    __u64 mono_ns;
    __u32 pid;
    __u32 cpu;
    __u32 kind;
    __u32 frame_hint;
};

struct {
    __uint(type, BPF_MAP_TYPE_RINGBUF);
    __uint(max_entries, RINGBUF_SIZE);
} robo_events SEC(".maps");

// ringbuf 满时的丢包计数：用户态必须把它计入 WindowStats::ringbuf_drops，
// 否则门禁会拿残缺证据给出假阳性结论。
struct {
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, 1);
    __type(key, __u32);
    __type(value, __u64);
} robo_drops SEC(".maps");

static __always_inline void emit(__u32 kind, __u32 pid, __u32 frame_hint) {
    struct robo_event *e = bpf_ringbuf_reserve(&robo_events, sizeof(*e), 0);
    if (!e) {
        __u32 key = 0;
        __u64 *lost = bpf_map_lookup_elem(&robo_drops, &key);
        if (lost) {
            __sync_fetch_and_add(lost, 1);
        }
        return;
    }
    e->mono_ns = bpf_ktime_get_ns();
    e->pid = pid;
    e->cpu = bpf_get_smp_processor_id();
    e->kind = kind;
    e->frame_hint = frame_hint;
    bpf_ringbuf_submit(e, 0);
}

SEC("tp_btf/sched_switch")
int BPF_PROG(on_sched_switch, bool preempt, struct task_struct *prev, struct task_struct *next) {
    (void)preempt;
    (void)prev;
    emit(EV_SCHED_SWITCH, (__u32)BPF_CORE_READ(next, pid), 0);
    return 0;
}

SEC("tp_btf/sched_wakeup")
int BPF_PROG(on_sched_wakeup, struct task_struct *p) {
    emit(EV_SCHED_WAKEUP, (__u32)BPF_CORE_READ(p, pid), 0);
    return 0;
}

SEC("tp_btf/mm_vmscan_direct_reclaim_begin")
int BPF_PROG(on_direct_reclaim, int order, gfp_t gfp_flags) {
    (void)gfp_flags;
    emit(EV_DIRECT_RECLAIM, (__u32)(bpf_get_current_pid_tgid() >> 32), (__u32)order);
    return 0;
}

SEC("kprobe/can_send")
int BPF_KPROBE(on_can_send, struct sk_buff *skb) {
    // 帧长只作 hint：CAN 报文没有统一 frame id，用户态用 (pid, len) 反推归属。
    emit(EV_CAN_SEND, (__u32)(bpf_get_current_pid_tgid() >> 32), (__u32)BPF_CORE_READ(skb, len));
    return 0;
}

char LICENSE[] SEC("license") = "Dual BSD/GPL";
