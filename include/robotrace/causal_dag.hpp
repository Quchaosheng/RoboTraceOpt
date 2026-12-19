#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "robotrace/event.hpp"

namespace robotrace {

struct PathResult {
    std::uint32_t frame_id{};
    bool complete{false};
    std::uint64_t total_ns{0};
    std::array<std::uint64_t, kHopCount> hop_ns{};
};

// 乱序输入按 frame 分组、组内按时间排序。统计(paths)与 Perfetto 导出共用这一次排序结果。
inline void sort_events(std::vector<Event>& events) {
    std::sort(events.begin(), events.end(), [](const Event& a, const Event& b) {
        return a.frame_id != b.frame_id ? a.frame_id < b.frame_id : a.ts_ns < b.ts_ns;
    });
}

// 输入必须已按 sort_events() 排好。hop_ns[i] 是"进入第 i 跳所花的时间"，故 hop_ns[0] 恒为 0。
// 这是完整性的唯一判定点：报告计数、总延迟与 Perfetto 异常标注/连线/计数器都看 PathResult.complete。
inline std::vector<PathResult> build_paths_from_sorted(const std::vector<Event>& events) {
    std::vector<PathResult> out;
    out.reserve(events.size() / kHopCount + 1);
    for (std::size_t i = 0; i < events.size();) {
        std::size_t j = i;
        while (j < events.size() && events[j].frame_id == events[i].frame_id) {
            ++j;
        }

        PathResult r;
        r.frame_id = events[i].frame_id;
        bool complete = (j - i) == kHopCount;
        for (std::size_t k = 0; complete && k < kHopCount; ++k) {
            if (static_cast<std::size_t>(events[i + k].hop) != k) {
                complete = false;
            } else if (k > 0 && events[i + k].ts_ns <= events[i + k - 1].ts_ns) {
                complete = false;
            }
        }

        if (complete) {
            r.complete = true;
            for (std::size_t k = 1; k < kHopCount; ++k) {
                r.hop_ns[k] = events[i + k].ts_ns - events[i + k - 1].ts_ns;
            }
            r.total_ns = events[i + kHopCount - 1].ts_ns - events[i].ts_ns;
        }
        out.push_back(r);
        i = j;
    }
    return out;
}

// 保留旧签名（接管并按值消费输入）；需要复用排序后的 events 时用 sort_events + build_paths_from_sorted。
inline std::vector<PathResult> build_paths(std::vector<Event> events) {
    sort_events(events);
    return build_paths_from_sorted(events);
}

}  // namespace robotrace
