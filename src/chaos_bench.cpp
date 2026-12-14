#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <thread>
#include <vector>

#include "robotrace/histogram.hpp"

#ifdef __linux__
#include <sched.h>
#include <sys/resource.h>
#else
#include <pthread.h>
#include <sys/qos.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;
constexpr std::uint64_t kPeriodNs = 1'000'000;  // 1kHz 控制环

struct RunResult {
    const char* group{""};
    const char* policy{"none"};
    std::size_t samples{0};
    double p50_us{0.0};
    double p99_us{0.0};
    double p999_us{0.0};
    double p9999_us{0.0};
    std::uint64_t preempt{0};
};

std::atomic<unsigned int> g_sink{0};

// 大块 memset 制造内存带宽与 LLC 压力，模拟同机推理负载。
void memory_storm(std::atomic<bool>& run) {
    constexpr std::size_t kBytes = 32u << 20;
    std::vector<unsigned char> buf(kBytes, 0x11);
    std::size_t probe = 0;
    while (run.load(std::memory_order_relaxed)) {
        std::memset(buf.data(), 0x5A, kBytes);
        probe = (probe + 4096) % kBytes;
        g_sink.store(buf[probe], std::memory_order_relaxed);  // 防止整段写被优化掉
    }
}

// 只让出 CPU、不睡眠：靠 yield 制造调度器切换干扰。
void yield_storm(std::atomic<bool>& run) {
    while (run.load(std::memory_order_relaxed)) {
        std::this_thread::yield();
    }
}

// 尽力提升优先级；失败不算错误，只是 guarded 组退化为普通调度。
const char* boost_priority() {
#ifdef __linux__
    sched_param p{};
    p.sched_priority = 80;
    if (sched_setscheduler(0, SCHED_FIFO, &p) == 0) {
        return "SCHED_FIFO:80";
    }
    if (setpriority(PRIO_PROCESS, 0, -10) == 0) {
        return "nice:-10";
    }
    return "none";
#else
    if (pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) == 0) {
        return "qos:user-interactive";
    }
    return "none";
#endif
}

RunResult run_loop(int seconds, bool guarded) {
    static robotrace::Histogram<65536> jitter;
    jitter.reset();

    std::atomic<bool> busy{true};
    std::thread t1(memory_storm, std::ref(busy));
    std::thread t2(memory_storm, std::ref(busy));
    std::thread t3(yield_storm, std::ref(busy));

    RunResult r;
    r.group = guarded ? "guarded" : "bare";
    r.policy = guarded ? boost_priority() : "none";

    const std::size_t iters = static_cast<std::size_t>(seconds) * 1000;
    auto next = Clock::now();
    std::uint64_t preempt = 0;
    for (std::size_t i = 0; i < iters; ++i) {
        next += std::chrono::nanoseconds(kPeriodNs);
        std::this_thread::sleep_until(next);
        const auto now = Clock::now();
        const auto late = std::chrono::duration_cast<std::chrono::nanoseconds>(now - next).count();
        const std::uint64_t j = static_cast<std::uint64_t>(late < 0 ? -late : late);
        jitter.record(j);
        if (j > kPeriodNs) {
            ++preempt;  // 晚于一个完整周期视为被抢占/未按时唤醒
            next = now;  // 放弃补跑落后周期，避免连续零延迟样本
        }
    }

    busy.store(false);
    t1.join();
    t2.join();
    t3.join();

    r.samples = jitter.count();
    r.p50_us = static_cast<double>(jitter.quantile(0.5)) / 1000.0;
    r.p99_us = static_cast<double>(jitter.quantile(0.99)) / 1000.0;
    r.p999_us = static_cast<double>(jitter.quantile(0.999)) / 1000.0;
    r.p9999_us = static_cast<double>(jitter.quantile(0.9999)) / 1000.0;
    r.preempt = preempt;
    return r;
}

}  // namespace

int main(int argc, char** argv) {
    int seconds = 2;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) {
            seconds = std::atoi(argv[++i]);
        } else {
            std::fprintf(stderr, "usage: chaos_bench [--seconds N]\n");
            return 64;
        }
    }
    if (seconds < 1 || seconds > 60) {
        std::fprintf(stderr, "chaos_bench: --seconds must be 1..60\n");
        return 64;
    }

    std::printf("=== chaos_bench: 1kHz control loop under memory-bandwidth storm ===\n");
    std::printf("jitter = |wake - deadline|, preempt = wakes later than one full period (%llu ns)\n",
                static_cast<unsigned long long>(kPeriodNs));

    const RunResult bare = run_loop(seconds, false);
    const RunResult guarded = run_loop(seconds, true);

    std::printf("\n%-8s %-20s %8s %10s %10s %11s %12s %9s\n", "group", "policy", "samples", "P50(us)", "P99(us)",
                "P99.9(us)", "P99.99(us)", "preempt");
    const RunResult* rows[2] = {&bare, &guarded};
    for (const RunResult* r : rows) {
        std::printf("%-8s %-20s %8zu %10.2f %10.2f %11.2f %12.2f %9llu\n", r->group, r->policy, r->samples,
                    r->p50_us, r->p99_us, r->p999_us, r->p9999_us,
                    static_cast<unsigned long long>(r->preempt));
    }
#if !defined(__linux__)
    std::printf("\nnote: non-Linux host, no SCHED_FIFO; guarded raises pthread QoS best-effort only.\n");
#else
    if (std::strcmp(guarded.policy, "none") == 0) {
        std::printf("\nnote: guarded 组未能提升优先级（SCHED_FIFO 需 root/CAP_SYS_NICE，nice -10 需 RLIMIT_NICE）；\n"
                    "      两组均在 SCHED_OTHER 下运行，本次只是降级路径的抖动观测，不是优先级 A/B。\n");
    }
#endif
    return 0;
}
