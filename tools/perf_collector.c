// SPDX-License-Identifier: MIT
// Linux 硬件 PMU 采集器：用 perf_event_open 读实时核的 IPC 与 LLC miss。
//
// 这是 RoboTraceOpt 门禁里 `stressed_ipc` 的真实来源——否则那个字段只能靠人手填，
// 而手填的数字在面试里一戳就破。
//
// 只在 Linux 上编译（需要 <linux/perf_event.h>、CAP_PERFMON 或 root）。
// macOS 没有 perf_event_open，本文件不参与 macOS 构建。
//
// 用法：
//   sudo ./perf_collector --pid <目标线程 tid> --ms 2000
//   输出：cycles / instructions / LLC-misses / IPC / miss-rate
#include <errno.h>
#include <linux/perf_event.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int perf_open(struct perf_event_attr* attr, pid_t pid) {
    return (int)syscall(SYS_perf_event_open, attr, pid, -1, -1, 0);
}

static long read_counter(int fd) {
    long long v = 0;
    if (read(fd, &v, sizeof v) != (ssize_t)sizeof v) return -1;
    return (long)v;
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void usage(FILE* out) {
    fprintf(out,
            "usage: perf_collector [--pid TID] [--ms N]\n"
            "  用 perf_event_open 读 cycles / instructions / LLC-misses，输出 IPC。\n"
            "  --pid TID  目标线程（默认 0 = 当前进程主线程）\n"
            "  --ms N     采样窗口毫秒数（默认 2000）\n"
            "  --help     打印本帮助\n"
            "  需要 root / CAP_PERFMON，且 kernel.perf_event_paranoid 允许硬件事件；\n"
            "  权限不足时不会输出任何伪造数字，而是以退出码 1 报 EPERM。\n");
}

int main(int argc, char** argv) {
    pid_t pid = 0;  // 0 = 当前进程
    int ms = 2000;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--pid") == 0 && i + 1 < argc) pid = (pid_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--ms") == 0 && i + 1 < argc) ms = atoi(argv[++i]);
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(stdout);
            return 0;
        }
        else {
            usage(stderr);
            return 2;
        }
    }
    if (ms <= 0) {
        fprintf(stderr, "perf_collector: --ms 必须为正整数\n");
        return 2;
    }

    struct perf_event_attr cycles = {0};
    cycles.type = PERF_TYPE_HARDWARE;
    cycles.size = sizeof cycles;
    cycles.config = PERF_COUNT_HW_CPU_CYCLES;
    cycles.disabled = 1;
    cycles.exclude_kernel = 0;
    cycles.exclude_hv = 1;

    struct perf_event_attr insns = cycles;
    insns.config = PERF_COUNT_HW_INSTRUCTIONS;

    struct perf_event_attr llc = cycles;
    llc.type = PERF_TYPE_HW_CACHE;
    llc.config = PERF_COUNT_HW_CACHE_LL | (PERF_COUNT_HW_CACHE_OP_READ << 8) |
                 (PERF_COUNT_HW_CACHE_RESULT_MISS << 16);

    const int fd_cycles = perf_open(&cycles, pid);
    const int fd_insns = perf_open(&insns, pid);
    const int fd_llc = perf_open(&llc, pid);
    if (fd_cycles < 0 || fd_insns < 0 || fd_llc < 0) {
        const int err = errno;
        fprintf(stderr,
                "perf_event_open 失败：%s (errno=%d, pid=%d)\n"
                "常见原因：需要 root 或 CAP_PERFMON；容器里被 seccomp 拦掉；\n"
                "paranoid 级别过高（sudo sysctl kernel.perf_event_paranoid=1）。\n"
                "当前 perf_event_paranoid 见 /proc/sys/kernel/perf_event_paranoid。\n",
                strerror(err), err, (int)pid);
        return 1;
    }

    ioctl(fd_cycles, PERF_EVENT_IOC_RESET, 0);
    ioctl(fd_insns, PERF_EVENT_IOC_RESET, 0);
    ioctl(fd_llc, PERF_EVENT_IOC_RESET, 0);
    ioctl(fd_cycles, PERF_EVENT_IOC_ENABLE, 0);
    ioctl(fd_insns, PERF_EVENT_IOC_ENABLE, 0);
    ioctl(fd_llc, PERF_EVENT_IOC_ENABLE, 0);

    const double t0 = now_s();
    usleep((useconds_t)ms * 1000);
    const double t1 = now_s();

    ioctl(fd_cycles, PERF_EVENT_IOC_DISABLE, 0);
    ioctl(fd_insns, PERF_EVENT_IOC_DISABLE, 0);
    ioctl(fd_llc, PERF_EVENT_IOC_DISABLE, 0);

    const long cycles_v = read_counter(fd_cycles);
    const long insns_v = read_counter(fd_insns);
    const long llc_v = read_counter(fd_llc);
    const double ipc = cycles_v > 0 ? (double)insns_v / (double)cycles_v : 0.0;

    printf("window_s     %.3f\n", t1 - t0);
    printf("cycles       %ld\n", cycles_v);
    printf("instructions %ld\n", insns_v);
    printf("llc_misses   %ld\n", llc_v);
    printf("ipc          %.3f   <- 直接喂给 WindowStats::stressed_ipc\n", ipc);
    printf("llc_miss_rate %.4f\n", insns_v > 0 ? (double)llc_v / (double)insns_v : 0.0);

    close(fd_cycles);
    close(fd_insns);
    close(fd_llc);
    return 0;
}
