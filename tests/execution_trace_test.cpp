// tests/execution_trace_test.cpp — W10: causal observability (trace.hpp).
//
// The gate this file pins:
//   * correlate() joins one task's journal records into per-operation chains:
//     intent, authorization, scope, result telemetry, verification id and the
//     terminal state all land on the same operation, keyed by node id;
//   * the join never invents: a task with no records reports found=false, and
//     fields without a record stay empty;
//   * TraceReport::to_json() is byte-stable;
//   * replay_report() is the deterministic verifier report: two in-process
//     replays of the same directory produce identical canonical streams and
//     identical report bytes, damaged journals included (damage is reported,
//     never guessed at);
//   * the checked-in corpus (tests/fixtures/execution_replay/basic) replays to
//     the checked-in expected report, byte for byte.
#include "dd/execution/trace.hpp"
#include "dd/execution/journal.hpp"
#include "dd/execution/graph.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include <unistd.h>

using namespace dd::execution;
namespace core = dd::core;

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
                ("trace-" + std::to_string(::getpid())))
            .string();
    }();
    return s;
}

static int g_seq = 0;
static std::string fresh_dir(const char* name) {
    const auto p = std::filesystem::path(tmp_root()) /
                   (std::string(name) + "-" + std::to_string(++g_seq));
    std::error_code ec;
    std::filesystem::create_directories(p, ec);
    return p.string();
}

static void test_tmp_cleanup() {
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::path(tmp_root()), ec);
}

// ---- a synthetic journal with fixed timestamps, in the shape the scheduler
// writes after W10 ----

static core::Json obj(std::initializer_list<std::pair<const char*, core::Json>> kv) {
    core::Json o = core::json_obj();
    for (const auto& e : kv) core::obj_set(o, e.first, e.second);
    return o;
}

static core::Json arr_of(std::initializer_list<core::Json> items) {
    core::Json a = core::json_arr();
    for (const auto& it : items) core::arr_push(a, it);
    return a;
}

static void append_ev(Journal& j, const char* node_id, EventType type,
                      std::uint64_t ts, core::Json payload) {
    JournalEvent ev;
    ev.task_id = "trace-task";
    ev.node_id = node_id;
    ev.timestamp_ns = ts;
    ev.type = type;
    ev.graph_revision = "rev-fixed";
    ev.payload = std::move(payload);
    j.append(ev);
}

static std::string build_journal(const std::string& dir) {
    std::string err;
    auto j = Journal::open(dir, {}, &err);
    if (!j) {
        std::cerr << "journal open failed: " << err << "\n";
        std::exit(1);
    }
    const std::uint64_t t0 = 1700000000000000000ull;
    append_ev(*j, "", EventType::TaskCreated, t0 + 0, core::json_obj());
    append_ev(*j, "", EventType::GraphValidated, t0 + 1,
              obj({{"workspace", core::json_str("/ws")},
                   {"source_revision", core::json_str("rev-fixed")},
                   {"registry_generation", core::json_num(7.0)},
                   {"nodes", core::json_num(1.0)},
                   {"grants", core::json_arr()}}));
    append_ev(*j, "n0", EventType::NodeAuthorized, t0 + 2,
              obj({{"granted", core::json_bool(true)},
                   {"capabilities", arr_of({core::json_str("files.write")})}}));
    append_ev(*j, "n0", EventType::OperationIntent, t0 + 3,
              obj({{"tool", core::json_str("fx_write")},
                   {"operation_id", core::json_str("n0@abcdef0123456789")},
                   {"effect", core::json_str("write_fs")},
                   {"retry", core::json_str("idempotent")},
                   {"parallel", core::json_str("path_scoped")},
                   {"scope_paths", arr_of({core::json_str("/ws/a.txt")})},
                   {"program", core::json_str("")},
                   {"endpoint", core::json_str("")},
                   {"workspace", core::json_str("/ws")},
                   {"source_revision", core::json_str("rev-fixed")},
                   {"registry_generation", core::json_num(7.0)}}));
    append_ev(*j, "n0", EventType::OperationResult, t0 + 4,
              obj({{"ok", core::json_bool(true)},
                   {"operation_id", core::json_str("n0@abcdef0123456789")},
                   {"result_category", core::json_str("ok")},
                   {"duration_ns", core::json_num(1234.0)},
                   {"result_bytes", core::json_num(42.0)}}));
    append_ev(*j, "n0", EventType::ArtifactHashRecorded, t0 + 5,
              obj({{"artifact_id", core::json_str("deadbeef")},
                   {"operation_id", core::json_str("n0@abcdef0123456789")},
                   {"result_bytes", core::json_num(42.0)}}));
    append_ev(*j, "n0", EventType::VerificationStarted, t0 + 6,
              obj({{"verification_id", core::json_str("n0@abcdef0123456789:v")},
                   {"checks", arr_of({core::json_str("file exists")})},
                   {"verifier", core::json_str("w6-trivial")}}));
    append_ev(*j, "n0", EventType::CheckPassed, t0 + 7,
              obj({{"verification_id", core::json_str("n0@abcdef0123456789:v")},
                   {"basis", core::json_str("w6-trivial-verifier")}}));
    append_ev(*j, "n0", EventType::NodeCommitted, t0 + 8,
              obj({{"operation_id", core::json_str("n0@abcdef0123456789")},
                   {"verification_id", core::json_str("n0@abcdef0123456789:v")}}));
    append_ev(*j, "", EventType::TaskTerminal, t0 + 9,
              obj({{"committed", core::json_num(1.0)},
                   {"total", core::json_num(1.0)},
                   {"state", core::json_str("succeeded")},
                   {"concurrency_cap", core::json_num(2.0)},
                   {"throttled_batches", core::json_num(0.0)},
                   {"throttle_reasons", core::json_arr()}}));
    return dir;
}

static void test_correlate() {
    const std::string dir = build_journal(fresh_dir("j"));
    const TraceReport rep = correlate(dir, "trace-task");
    CHECK(rep.found);
    CHECK(rep.records == 10);
    CHECK(rep.graph_revision == "rev-fixed");
    CHECK(rep.operations.size() == 1);
    const TraceOperation& op = rep.operations[0];
    CHECK(op.node_id == "n0");
    CHECK(op.operation_id == "n0@abcdef0123456789");
    CHECK(op.tool == "fx_write");
    CHECK(op.effect == "write_fs");
    CHECK(op.retry == "idempotent");
    CHECK(op.parallel == "path_scoped");
    CHECK(op.scope_paths.size() == 1 && op.scope_paths[0] == "/ws/a.txt");
    CHECK(op.workspace == "/ws");
    CHECK(op.source_revision == "rev-fixed");
    CHECK(op.registry_generation == 7);
    CHECK(op.authorized);
    CHECK(op.authorization == "granted");
    CHECK(op.has_result && op.ok);
    CHECK(op.duration_ns == 1234);
    CHECK(op.result_bytes == 42);
    CHECK(op.artifact_id == "deadbeef");
    CHECK(op.verification_id == "n0@abcdef0123456789:v");
    CHECK(op.verified);
    CHECK(op.terminal == "committed");
    CHECK(op.first_seq < op.last_seq);
    // The task summary is the TaskTerminal payload.
    const core::Json* committed = core::json_get(rep.task_summary, "committed");
    CHECK(committed && committed->type == core::Json::Num && committed->num == 1.0);

    // Byte-stable serialization.
    CHECK(core::json_dump(rep.to_json()) == core::json_dump(rep.to_json()));

    // The narrative answers the §10 question.
    const std::string narr = rep.narrative();
    CHECK(narr.find("fx_write") != std::string::npos);
    CHECK(narr.find("granted") != std::string::npos);
    CHECK(narr.find("/ws/a.txt") != std::string::npos);
    CHECK(narr.find("committed") != std::string::npos);

    // A task with no records is reported, never invented.
    const TraceReport missing = correlate(dir, "no-such-task");
    CHECK(!missing.found);
    CHECK(missing.operations.empty());
    CHECK(missing.records == 0);
}

static void test_replay_report_determinism() {
    const std::string dir = build_journal(fresh_dir("j2"));
    const ReplayReport r1 = replay_report(dir);
    const ReplayReport r2 = replay_report(dir);
    CHECK(r1.deterministic);
    CHECK(r2.deterministic);
    CHECK(r1.records == 10);
    CHECK(core::json_dump(r1.report) == core::json_dump(r2.report));

    // The report carries the telemetry aggregates and the reconstruction.
    const core::Json* tel = core::json_get(r1.report, "telemetry");
    CHECK(tel);
    const core::Json* ops = core::json_get(*tel, "operations");
    CHECK(ops && ops->num == 1.0);
    const core::Json* dur = core::json_get(*tel, "duration_ns");
    CHECK(dur);
    const core::Json* p95 = core::json_get(*dur, "p95_ns");
    CHECK(p95 && p95->num == 1234.0);
    const core::Json* rec = core::json_get(r1.report, "reconstruction");
    CHECK(rec);
    const core::Json* clean = core::json_get(*rec, "clean");
    CHECK(clean && clean->b);
}

static void test_replay_report_damaged() {
    const std::string dir = build_journal(fresh_dir("j3"));
    // Copy the journal and cut the last 8 bytes: a torn tail.
    const std::string copy = fresh_dir("j3-copy");
    std::filesystem::copy(dir, copy,
                          std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::overwrite_existing);
    const auto segs = Journal::segments(copy);
    CHECK(!segs.empty());
    const auto sp = Journal::segment_path(copy, segs.back());
    std::ifstream in(sp, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
    std::ofstream out(sp, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size() - 8));
    out.close();

    const ReplayReport r1 = replay_report(copy);
    const ReplayReport r2 = replay_report(copy);
    // Damage is reported, never guessed at — and two replays still agree.
    CHECK(r1.deterministic);
    CHECK(r2.deterministic);
    CHECK(core::json_dump(r1.report) == core::json_dump(r2.report));
    CHECK(r1.records < 10);  // the torn record is cut, not handed over
    const core::Json* ri = core::json_get(r1.report, "replay_info");
    CHECK(ri);
    const core::Json* torn = core::json_get(*ri, "torn_bytes");
    // The whole unverified tail counts as torn -- the last record minus the
    // 8 bytes cut from it.
    CHECK(torn && torn->num > 0.0 && torn->num < 1024.0);
}

static void test_corpus() {
    const std::string dir = "tests/fixtures/execution_replay/basic/journal";
    if (!std::filesystem::exists(dir)) {
        std::cerr << "corpus missing: " << dir << " (generate it first)\n";
        ++failures;
        return;
    }
    const ReplayReport r = replay_report(dir);
    CHECK(r.deterministic);
    std::ifstream expected("tests/fixtures/execution_replay/basic/expected_report.json");
    const std::string want((std::istreambuf_iterator<char>(expected)),
                           std::istreambuf_iterator<char>());
    // Trim the trailing newline the generator wrote.
    std::string want_t = want;
    while (!want_t.empty() && (want_t.back() == '\n' || want_t.back() == ' ')) want_t.pop_back();
    CHECK(core::json_dump(r.report) == want_t);
}

int main() {
    test_correlate();
    test_replay_report_determinism();
    test_replay_report_damaged();
    test_corpus();
    test_tmp_cleanup();

    if (failures == 0) {
        std::cout << "execution_trace_test: all checks passed\n";
        return 0;
    }
    std::cerr << "execution_trace_test: " << failures << " check(s) failed\n";
    return 1;
}