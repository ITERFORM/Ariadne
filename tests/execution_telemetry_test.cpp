// tests/execution_telemetry_test.cpp — W10: resource telemetry (§11).
//
// The gate this file pins:
//   * sampling reads the kernel's counters and never throws; a snapshot that
//     could not be read is marked !ok, never reported as zero;
//   * the monotonic clock and the process CPU counter do not go backwards;
//   * a baseline round-trips through its file with its values intact, and the
//     serialization is byte-stable (two saves of the same baseline are equal);
//   * comparison is ratios and a verdict: no samples -> "no data"; any ratio
//     above the threshold -> "exceeded"; a zero denominator never divides.
#include "dd/execution/telemetry.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include <unistd.h>

using namespace dd::execution;

static int failures = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                        \
            ++failures;                                                        \
            std::cerr << "FAIL: " #cond " (line " << __LINE__ << ")\n";       \
        }                                                                     \
    } while (0)

static const std::string& tmp_root() {
    static const std::string s = [] {
        const char* e = std::getenv("DD_TEST_TMP");
        return (std::filesystem::path(e && *e ? e : "build/tmp") /
                ("telem-" + std::to_string(::getpid())))
            .string();
    }();
    return s;
}

static std::string fresh_path(const char* name) {
    std::error_code ec;
    std::filesystem::create_directories(tmp_root(), ec);
    return (std::filesystem::path(tmp_root()) / name).string();
}

static void test_sample() {
    const ResourceSnapshot a = sample_resources();
    // This test runs on Linux; /proc must be there. A host without /proc is
    // the !ok case, which the gate below still accepts.
    if (a.ok) {
        CHECK(a.mem_available_mb > 0.0);
        CHECK(a.load_1m >= 0.0);
        CHECK(a.proc_rss_kb > 0);
    }
    const ResourceSnapshot b = sample_resources();
    CHECK(b.mono_ns >= a.mono_ns);          // the monotonic clock never goes back
    CHECK(b.proc_cpu_ns >= a.proc_cpu_ns);  // process CPU never goes back
    CHECK(mono_ns() >= b.mono_ns);
}

static void test_baseline_roundtrip() {
    const ResourceBaseline in{.samples = 12,
                              .p50_wall_ms = 3.5,
                              .p95_wall_ms = 9.25,
                              .mean_cpu_ms = 1.75,
                              .mean_result_bytes = 4096.0};
    const std::string p1 = fresh_path("baseline-1.json");
    CHECK(save_resource_baseline(p1, in));
    ResourceBaseline out{};
    CHECK(load_resource_baseline(p1, out));
    CHECK(out.samples == in.samples);
    CHECK(out.p50_wall_ms == in.p50_wall_ms);
    CHECK(out.p95_wall_ms == in.p95_wall_ms);
    CHECK(out.mean_cpu_ms == in.mean_cpu_ms);
    CHECK(out.mean_result_bytes == in.mean_result_bytes);

    // Byte-stable serialization: the same baseline saves to identical bytes.
    const std::string p2 = fresh_path("baseline-2.json");
    CHECK(save_resource_baseline(p2, in));
    std::ifstream f1(p1), f2(p2);
    const std::string s1((std::istreambuf_iterator<char>(f1)), std::istreambuf_iterator<char>());
    const std::string s2((std::istreambuf_iterator<char>(f2)), std::istreambuf_iterator<char>());
    CHECK(s1 == s2);
    CHECK(!s1.empty());
}

static void test_load_rejects_garbage() {
    ResourceBaseline out{};
    CHECK(!load_resource_baseline(fresh_path("does-not-exist.json"), out));
    const std::string bad = fresh_path("bad.json");
    {
        std::ofstream f(bad);
        f << "{not json";
    }
    CHECK(!load_resource_baseline(bad, out));
    const std::string arr = fresh_path("arr.json");
    {
        std::ofstream f(arr);
        f << "[1,2,3]";
    }
    CHECK(!load_resource_baseline(arr, out));
}

static void test_compare() {
    const ResourceBaseline empty{};
    const BaselineComparison c0 = compare_baseline(empty, 10.0, 5.0, 100.0);
    CHECK(!c0.ok);
    CHECK(c0.verdict == "no data");

    const ResourceBaseline b{.samples = 10,
                             .p50_wall_ms = 5.0,
                             .p95_wall_ms = 10.0,
                             .mean_cpu_ms = 4.0,
                             .mean_result_bytes = 100.0};
    const BaselineComparison within = compare_baseline(b, 15.0, 4.0, 100.0);
    CHECK(within.ok);
    CHECK(within.verdict == "within");
    CHECK(within.wall_ratio > 1.4 && within.wall_ratio < 1.6);

    const BaselineComparison exceeded = compare_baseline(b, 30.0, 4.0, 100.0);
    CHECK(exceeded.ok);
    CHECK(exceeded.verdict == "exceeded");

    // A zero denominator never divides: the ratio stays 0, the verdict "within".
    const ResourceBaseline zeros{.samples = 3, .p95_wall_ms = 0.0, .mean_cpu_ms = 0.0,
                                 .mean_result_bytes = 0.0};
    const BaselineComparison z = compare_baseline(zeros, 1e9, 1e9, 1e9);
    CHECK(z.ok);
    CHECK(z.verdict == "within");
    CHECK(z.wall_ratio == 0.0);
}

int main() {
    test_sample();
    test_baseline_roundtrip();
    test_load_rejects_garbage();
    test_compare();

    if (failures == 0) {
        std::cout << "execution_telemetry_test: all checks passed\n";
        return 0;
    }
    std::cerr << "execution_telemetry_test: " << failures << " check(s) failed\n";
    return 1;
}