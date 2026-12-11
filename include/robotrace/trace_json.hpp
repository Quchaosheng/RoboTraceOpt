#pragma once
#include <cstdint>
#include <cstdio>
#include <string>

namespace robotrace {

// 生成 Perfetto 可加载的 JSON：切片 ph=X，因果连线 ph=s/f。
class TraceWriter {
 public:
    void slice(const char* name, std::uint64_t ts_us, std::uint64_t dur_us, std::int32_t tid) {
        comma();
        body_ += "{\"name\":\"";
        append_escaped(body_, name);
        body_ += "\",\"ph\":\"X\",\"ts\":";
        body_ += std::to_string(ts_us);
        body_ += ",\"dur\":";
        body_ += std::to_string(dur_us);
        body_ += ",\"pid\":1,\"tid\":";
        body_ += std::to_string(tid);
        body_ += '}';
    }

    void flow_start(std::uint64_t ts_us, std::int32_t tid, std::uint32_t bind_id) {
        flow('s', ts_us, tid, bind_id);
    }

    void flow_finish(std::uint64_t ts_us, std::int32_t tid, std::uint32_t bind_id) {
        flow('f', ts_us, tid, bind_id);
    }

    std::string finish() { return std::string("{\"traceEvents\":[").append(body_).append("]}"); }

 private:
    void comma() {
        if (!first_) {
            body_ += ',';
        }
        first_ = false;
    }

    void flow(char ph, std::uint64_t ts_us, std::int32_t tid, std::uint32_t bind_id) {
        comma();
        const std::string id = std::to_string(bind_id);
        body_ += "{\"ph\":\"";
        body_ += ph;
        body_ += "\",\"id\":";
        body_ += id;
        body_ += ",\"bind_id\":";
        body_ += id;
        body_ += ",\"cat\":\"causal\",\"ts\":";
        body_ += std::to_string(ts_us);
        body_ += ",\"pid\":1,\"tid\":";
        body_ += std::to_string(tid);
        body_ += '}';
    }

    // 控制字符也走 \u00XX：JSON 里不允许出现裸换行。
    static void append_escaped(std::string& out, const char* s) {
        for (; s != nullptr && *s != '\0'; ++s) {
            const unsigned char c = static_cast<unsigned char>(*s);
            if (c == '"' || c == '\\') {
                out += '\\';
                out += static_cast<char>(c);
            } else if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(c));
                out += buf;
            } else {
                out += static_cast<char>(c);
            }
        }
    }

    std::string body_;
    bool first_{true};
};

}  // namespace robotrace
