// tests/execution_coordinator_test.cpp — W10: the coordinator's durable trace.
//
// The gate this file pins:
//   * a handled batch leaves a journal under <journal_dir>/<task id>/ and an
//     artifact store entry for every result above the threshold; the journal
//     replays deterministically and correlates to one committed operation
//     carrying the registry generation and the workspace;
//   * results pass through byte-identically: the fabric never rewrites a tool
//     result on its way back to the call order;
//   * a journal that cannot be opened declines the batch — the legacy path
//     still runs the calls, and the decline says why nothing was journaled;
//   * an unclassified tool declines before anything is journaled;
//   * with no journal_dir configured, the fabric runs unpersisted (the
//     pre-W10 behaviour) and nothing is created.
#include "dd/execution/coordinator.hpp"
#include "dd/execution/artifact.hpp"
#include "dd/execution/trace.hpp"

#include "dd/core/json.hpp"
#include "dd/core/message.hpp"
#include "dd/tools/registry.hpp"
#include "dd/tools/tool.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include <unistd.h>

using namespace dd::execution;
using dd::tools::ToolRegistry;
using dd::tools::ToolEntry;
using dd::tools::Effect;
using dd::tools::Retry;
using dd::tools::Parallel;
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
                ("coord-" + std::to_string(::getpid())))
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

static struct TmpCleanup {
    std::string dir = tmp_root();
    ~TmpCleanup() {
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(dir), ec);
    }
} g_tmp_cleanup;

// ---- registry ----

static core::Json path_schema() {
    core::Json params = core::json_obj();
    core::Json props = core::json_obj();
    core::Json path = core::json_obj();
    core::obj_set(path, "type", core::json_str("string"));
    core::obj_set(props, "path", path);
    core::obj_set(params, "type", core::json_str("object"));
    core::obj_set(params, "properties", props);
    core::Json required = core::json_arr();
    core::arr_push(required, core::json_str("path"));
    core::obj_set(params, "required", required);
    core::Json schema = core::json_obj();
    core::obj_set(schema, "description", core::json_str("d"));
    core::obj_set(schema, "parameters", params);
    return schema;
}

// A write tool that succeeds and returns a fixed JSON object. The `big` flag
// makes the result exceed a small artifact threshold.
static void register_fx_write(ToolRegistry& reg, bool big) {
    ToolEntry entry;
    entry.name = "fx_write";
    entry.contract = {Effect::WriteFs, Retry::Idempotent, Parallel::PathScoped};
    entry.schema = path_schema();
    entry.handler = [big](const core::Json&) {
        core::Json o = core::json_obj();
        core::obj_set(o, "ok", core::json_bool(true));
        if (big) {
            core::Json pad = core::json_obj();
            core::obj_set(pad, "filler", core::json_str(std::string(4096, 'x')));
            core::obj_set(o, "data", pad);
        }
        return core::json_dump(o);
    };
    reg.register_tool(entry);
}

static void register_fx_unknown(ToolRegistry& reg) {
    ToolEntry entry;
    entry.name = "fx_unknown";
    entry.contract = {Effect::Unknown, Retry::Unknown, Parallel::Unknown};
    entry.schema = path_schema();
    reg.register_tool(entry);
}

static core::ToolCall write_call(const std::string& path) {
    core::ToolCall c;
    c.id = "c1";
    c.name = "fx_write";
    core::Json args = core::json_obj();
    core::obj_set(args, "path", core::json_str(path));
    c.arguments = core::json_dump(args);
    return c;
}

// ---- tests ----

static void test_disabled_declines() {
    ToolRegistry reg;
    register_fx_write(reg, false);
    CoordinatorOptions opt;  // enabled = false
    ExecutionCoordinator coord(&reg, opt);
    const auto r = coord.run({write_call("/tmp/unused")});
    CHECK(!r.handled);
    CHECK(r.decline_reason.find("disabled") != std::string::npos);
}

static void test_unclassified_declines() {
    const std::string ws = fresh_dir("ws");
    ToolRegistry reg;
    register_fx_unknown(reg);
    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.journal_dir = fresh_dir("jd");
    ExecutionCoordinator coord(&reg, opt);
    core::ToolCall c;
    c.id = "c1";
    c.name = "fx_unknown";
    c.arguments = "{}";
    const auto r = coord.run({c});
    CHECK(!r.handled);
    CHECK(r.decline_reason.find("classified") != std::string::npos);
}

static void test_run_journals_and_artifacts() {
    const std::string ws = fresh_dir("ws2");
    const std::string jroot = fresh_dir("jr");
    const std::string aroot = fresh_dir("ar");
    ToolRegistry reg;
    register_fx_write(reg, true);  // big result
    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.journal_dir = jroot;
    opt.artifact_dir = aroot;
    opt.artifact_threshold_bytes = 16;  // the 4 KB result must be stored
    ExecutionCoordinator coord(&reg, opt);

    const std::string target = ws + "/x.txt";
    const auto r = coord.run({write_call(target)});
    CHECK(r.handled);
    CHECK(r.results.size() == 1);
    // The result passed through: the handler's exact JSON, byte-identical.
    {
        core::Json o = core::json_obj();
        core::obj_set(o, "ok", core::json_bool(true));
        core::Json pad = core::json_obj();
        core::obj_set(pad, "filler", core::json_str(std::string(4096, 'x')));
        core::obj_set(o, "data", pad);
        CHECK(r.results[0] == core::json_dump(o));
    }

    // Exactly one journal directory, keyed by the task id.
    std::vector<std::string> task_dirs;
    for (const auto& e : std::filesystem::directory_iterator(jroot))
        if (e.is_directory()) task_dirs.push_back(e.path().filename());
    CHECK(task_dirs.size() == 1);
    const std::string task_id = task_dirs[0];
    CHECK(task_id.rfind("fabric-", 0) == 0);

    // The journal replays deterministically and correlates to one operation.
    const ReplayReport rep = replay_report(jroot + "/" + task_id);
    CHECK(rep.deterministic);
    CHECK(rep.records > 0);
    const TraceReport tr = correlate(jroot + "/" + task_id, task_id);
    CHECK(tr.found);
    CHECK(tr.operations.size() == 1);
    const TraceOperation& op = tr.operations[0];
    CHECK(op.tool == "fx_write");
    CHECK(op.workspace == ws);
    CHECK(op.registry_generation == reg.generation());
    CHECK(op.operation_id.rfind("n0@", 0) == 0);
    CHECK(op.terminal == "committed");
    CHECK(op.has_result && op.ok);
    CHECK(op.duration_ns > 0);
    CHECK(op.result_bytes > 16);

    // The large result lives in the artifact store, content-addressed.
    CHECK(!op.artifact_id.empty());
    CHECK(ArtifactStore::valid_id(op.artifact_id));
    auto store = ArtifactStore::open(aroot);
    CHECK(static_cast<bool>(store));
    std::string bytes;
    CHECK(store->get(op.artifact_id, bytes));
    CHECK(bytes == r.results[0]);
    // The journal carries the hash reference, not the bytes.
    CHECK(op.result_bytes == static_cast<std::uint64_t>(bytes.size()));
}

static void test_journal_failure_declines() {
    const std::string ws = fresh_dir("ws3");
    // A regular file where the journal root should be: Journal::open fails.
    const std::string blocker = fresh_dir("blk") + "/blocker";
    {
        std::ofstream f(blocker);
        f << "not a directory";
    }
    ToolRegistry reg;
    register_fx_write(reg, false);
    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.journal_dir = blocker + "/journals";
    ExecutionCoordinator coord(&reg, opt);
    const auto r = coord.run({write_call(ws + "/y.txt")});
    CHECK(!r.handled);
    CHECK(r.decline_reason.find("journal") != std::string::npos);
}

static void test_unpersisted_run() {
    const std::string ws = fresh_dir("ws4");
    ToolRegistry reg;
    register_fx_write(reg, false);
    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    // No journal_dir, no artifact_dir: the pre-W10 behaviour.
    ExecutionCoordinator coord(&reg, opt);
    const auto r = coord.run({write_call(ws + "/z.txt")});
    CHECK(r.handled);
    CHECK(r.results.size() == 1);
    CHECK(r.results[0].find("\"ok\"") != std::string::npos);
}

int main() {
    test_disabled_declines();
    test_unclassified_declines();
    test_run_journals_and_artifacts();
    test_journal_failure_declines();
    test_unpersisted_run();

    if (failures == 0) {
        std::cout << "execution_coordinator_test: all checks passed\n";
        return 0;
    }
    std::cerr << "execution_coordinator_test: " << failures << " check(s) failed\n";
    return 1;
}