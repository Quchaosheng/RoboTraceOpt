#pragma once
#include <cstddef>
#include <cstdint>

namespace robotrace {

// 7 个可选跳（hop）按流水线先后排列，顺序本身就是因果序。
enum class Hop : std::uint8_t {
    CamSof,
    DmaSync,
    GpuPrefill,
    GpuAction,
    ShmSwap,
    RtWakeup,
    CanAck,
    Count
};

inline constexpr std::size_t kHopCount = static_cast<std::size_t>(Hop::Count);

inline const char* hop_name(Hop h) {
    static constexpr const char* kNames[kHopCount] = {
        "cam_sof", "dma_sync", "gpu_prefill", "gpu_action", "shm_swap", "rt_wakeup", "can_ack"};
    const auto i = static_cast<std::size_t>(h);
    return i < kHopCount ? kNames[i] : "unknown";
}

struct Event {
    std::uint64_t ts_ns;
    std::uint32_t frame_id;
    std::uint32_t pid;
    std::uint16_t cpu;
    Hop hop;
};

}  // namespace robotrace
