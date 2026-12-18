#pragma once
#include <cstdint>
#include <cstdio>
#include <string>

namespace robotrace {

// 生成 Perfetto 可加载的 JSON：
//   切片 ph=X（有起止）、因果连线 ph=s/f（跨层箭头）、
//   计数器 ph=C（带宽/温度/队列深度这类连续量，在 Perfetto 里画成曲线）、
//   瞬时事件 ph=i（打点，如"ESTOP 触发"）。
// 四种事件覆盖了实际排障需要的全部形态。
class TraceWriter {
 public:
    // pid / args_json（完整 JSON 对象文本）可选：默认 pid=1、无 args，旧 7 跳调用输出保持不变。
    void slice(const char* name, std::uint64_t ts_us, std::uint64_t dur_us, std::int32_t tid,
               std::int32_t pid = 1, const std::string& args_json = {}) {
        comma();
        body_ += "{\"name\":\"";
        append_escaped(body_, name);
        body_ += "\",\"ph\":\"X\",\"ts\":";
        body_ += std::to_string(ts_us);
        body_ += ",\"dur\":";
        body_ += std::to_string(dur_us);
        body_ += ",\"pid\":";
        body_ += std::to_string(pid);
        body_ += ",\"tid\":";
        body_ += std::to_string(tid);
        if (!args_json.empty()) {
            body_ += ",\"args\":";
            body_ += args_json;
        }
        body_ += '}';
    }

    void flow_start(std::uint64_t ts_us, std::int32_t tid, std::uint32_t bind_id) {
        flow('s', ts_us, tid, bind_id);
    }

    void flow_finish(std::uint64_t ts_us, std::int32_t tid, std::uint32_t bind_id) {
        flow('f', ts_us, tid, bind_id);
    }

    // 计数器：同一 name 的连续采样会在 Perfetto 里连成一条曲线。
    // 适合放带宽占用、温度、队列深度、LLC miss 率这类"随时间变化的量"。
    void counter(const char* name, std::uint64_t ts_us, double value, std::int32_t tid) {
        comma();
        body_ += "{\"name\":\"";
        append_escaped(body_, name);
        body_ += "\",\"ph\":\"C\",\"ts\":";
        body_ += std::to_string(ts_us);
        body_ += ",\"pid\":1,\"tid\":";
        body_ += std::to_string(tid);
        body_ += ",\"args\":{\"";
        append_escaped(body_, name);
        body_ += "\":";
        body_ += format_number(value);
        body_ += "}}";
    }

    // 瞬时事件：没有时长，只标一个时刻。用于"状态切换""急停锁存"这类离散点。
    void instant(const char* name, std::uint64_t ts_us, std::int32_t tid, std::int32_t pid = 1,
                 const std::string& args_json = {}) {
        comma();
        body_ += "{\"name\":\"";
        append_escaped(body_, name);
        body_ += "\",\"ph\":\"i\",\"s\":\"t\",\"ts\":";
        body_ += std::to_string(ts_us);
        body_ += ",\"pid\":";
        body_ += std::to_string(pid);
        body_ += ",\"tid\":";
        body_ += std::to_string(tid);
        if (!args_json.empty()) {
            body_ += ",\"args\":";
            body_ += args_json;
        }
        body_ += '}';
    }

    // Perfetto / Chrome trace 的轨道元数据：进程/线程显示名。
    void process_name(std::int32_t pid, const std::string& name) {
        comma();
        body_ += "{\"name\":\"process_name\",\"ph\":\"M\",\"pid\":";
        body_ += std::to_string(pid);
        body_ += ",\"args\":{\"name\":";
        body_ += quote(name);
        body_ += "}}";
    }

    void thread_name(std::int32_t pid, std::int32_t tid, const std::string& name) {
        comma();
        body_ += "{\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":";
        body_ += std::to_string(pid);
        body_ += ",\"tid\":";
        body_ += std::to_string(tid);
        body_ += ",\"args\":{\"name\":";
        body_ += quote(name);
        body_ += "}}";
    }

    // JSON 字符串字面量（含引号）：供 args 里的任意文本复用同一套转义。
    static std::string quote(const std::string& s) {
        std::string out = "\"";
        append_escaped(out, s.c_str());
        out += '"';
        return out;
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

    // 数字格式化：避免 std::to_string 把 double 打成 6 位小数或 nan/inf 进 JSON。
    static std::string format_number(double v) {
        if (v != v || v > 1e300 || v < -1e300) return "0";  // NaN/Inf 不能进 JSON
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.6g", v);
        return std::string(buf);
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
