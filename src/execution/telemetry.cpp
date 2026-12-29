// src/execution/telemetry.cpp — W10 resource telemetry (§11).
#include "dd/execution/telemetry.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

#include <sys/resource.h>
#include <unistd.h>

#include "dd/core/json.hpp"

namespace dd::execution {
namespace {

std::string read_small_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// First number on the line starting with `key` (meminfo style "Key: value").
bool first_number_on(const std::string& text, const std::string& key, double& out) {
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t nl = text.find('\n', pos);
        std::string line = text.substr(pos, (nl == std::string::npos ? text.size() : nl) - pos);
        pos = (nl == std::string::npos) ? text.size() : nl + 1;
        if (line.rfind(key, 0) != 0) continue;
        const char* p = line.c_str() + key.size();
        char* end = nullptr;
        double v = std::strtod(p, &end);
        if (end == p) return false;
        out = v;
        return true;
    }
    return false;
}

}  // namespace

std::uint64_t mono_ns() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

std::uint64_t proc_cpu_ns() {
    struct rusage ru {};
    if (::getrusage(RUSAGE_SELF, &ru) != 0) return 0;
    auto to_ns = [](const struct timeval& tv) -> std::uint64_t {
        return static_cast<std::uint64_t>(tv.tv_sec) * 1000000000ull +
               static_cast<std::uint64_t>(tv.tv_usec) * 1000ull;
    };
    return to_ns(ru.ru_utime) + to_ns(ru.ru_stime);
}

ResourceSnapshot sample_resources() {
    ResourceSnapshot s;
    s.mono_ns = mono_ns();
    s.proc_cpu_ns = proc_cpu_ns();

    const std::string meminfo = read_small_file("/proc/meminfo");
    double mem_kb = 0.0;
    if (first_number_on(meminfo, "MemAvailable:", mem_kb)) s.mem_available_mb = mem_kb / 1024.0;

    const std::string loadavg = read_small_file("/proc/loadavg");
    {
        // /proc/loadavg: "0.42 0.30 0.25 1/234 5678"
        const char* p = loadavg.c_str();
        char* end = nullptr;
        double v = std::strtod(p, &end);
        if (end != p) s.load_1m = v;
    }

    const std::string statm = read_small_file("/proc/self/statm");
    {
        // statm: "size resident shared text libs data dt" (pages)
        std::istringstream is(statm);
        std::uint64_t size_pages = 0, resident_pages = 0;
        if (is >> size_pages >> resident_pages) {
            const long page_kb = ::sysconf(_SC_PAGESIZE) / 1024;
            if (page_kb > 0) s.proc_rss_kb = resident_pages * static_cast<std::uint64_t>(page_kb);
        }
    }

    s.ok = s.mem_available_mb > 0.0 || s.proc_cpu_ns > 0 || s.proc_rss_kb > 0;
    return s;
}

bool save_resource_baseline(const std::string& path, const ResourceBaseline& b) {
    core::Json o = core::json_obj();
    core::obj_set(o, "samples", core::json_num(static_cast<double>(b.samples)));
    core::obj_set(o, "p50_wall_ms", core::json_num(b.p50_wall_ms));
    core::obj_set(o, "p95_wall_ms", core::json_num(b.p95_wall_ms));
    core::obj_set(o, "mean_cpu_ms", core::json_num(b.mean_cpu_ms));
    core::obj_set(o, "mean_result_bytes", core::json_num(b.mean_result_bytes));
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f << core::json_dump(o);
    return static_cast<bool>(f);
}

bool load_resource_baseline(const std::string& path, ResourceBaseline& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    const std::string text = ss.str();
    if (text.empty()) return false;
    core::Json v;
    try {
        v = core::json_parse(text);
    } catch (const std::exception&) {
        return false;
    }
    if (v.type != core::Json::Obj) return false;
    const core::Json* samples = core::json_get(v, "samples");
    if (!samples || samples->type != core::Json::Num) return false;
    out.samples = static_cast<std::uint64_t>(samples->num);
    auto num = [&v](const char* key, double& dst) {
        const core::Json* j = core::json_get(v, key);
        if (j && j->type == core::Json::Num) {
            dst = j->num;
            return true;
        }
        return false;
    };
    num("p50_wall_ms", out.p50_wall_ms);
    num("p95_wall_ms", out.p95_wall_ms);
    num("mean_cpu_ms", out.mean_cpu_ms);
    num("mean_result_bytes", out.mean_result_bytes);
    return true;
}

BaselineComparison compare_baseline(const ResourceBaseline& baseline,
                                    double observed_p95_wall_ms,
                                    double observed_mean_cpu_ms,
                                    double observed_mean_result_bytes,
                                    double exceed_ratio) {
    BaselineComparison c;
    if (baseline.samples == 0) {
        c.verdict = "no data";
        return c;
    }
    c.ok = true;
    auto ratio = [](double observed, double base) {
        if (base <= 0.0 || observed < 0.0) return 0.0;
        return observed / base;
    };
    c.wall_ratio = ratio(observed_p95_wall_ms, baseline.p95_wall_ms);
    c.cpu_ratio = ratio(observed_mean_cpu_ms, baseline.mean_cpu_ms);
    c.bytes_ratio = ratio(observed_mean_result_bytes, baseline.mean_result_bytes);
    bool exceeded = false;
    for (double r : {c.wall_ratio, c.cpu_ratio, c.bytes_ratio}) {
        if (r > exceed_ratio) exceeded = true;
    }
    c.verdict = exceeded ? "exceeded" : "within";
    return c;
}

}  // namespace dd::execution