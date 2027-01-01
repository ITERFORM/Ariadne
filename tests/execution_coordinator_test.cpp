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
#include "dd/execution/journal.hpp"
#include "dd/execution/artifact.hpp"
#include "dd/execution/trace.hpp"

#include "dd/core/json.hpp"
#include "dd/core/message.hpp"
#include "dd/tools/registry.hpp"
#include "dd/tools/tool.hpp"

#include <atomic>
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <set>
#include <string>
#include <vector>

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
    // W12: the coordinator is not an issuer — the batch's capability must be
    // covered by a trusted grant handed to it.
    opt.grants = {CapabilityGrant{"files.write", "*", "operator", 0, 0}};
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

static void test_journal_failure_fails_closed() {
    const std::string ws = fresh_dir("ws3");
    // A regular file where the journal root should be: Journal::open fails.
    const std::string blocker = fresh_dir("blk") + "/blocker";
    {
        std::ofstream f(blocker);
        f << "not a directory";
    }
    int called = 0;
    ToolRegistry reg;
    ToolEntry entry;
    entry.name = "fx_write";
    entry.contract = {Effect::WriteFs, Retry::Idempotent, Parallel::PathScoped};
    entry.schema = path_schema();
    entry.handler = [&called](const core::Json&) {
        ++called;
        return std::string("{\"ok\":true}");
    };
    reg.register_tool(entry);

    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.journal_dir = blocker + "/journals";
    opt.grants = {CapabilityGrant{"files.write", "*", "operator", 0, 0}};
    ExecutionCoordinator coord(&reg, opt);
    const auto r = coord.run({write_call(ws + "/y.txt")});
    // W12: journal persistence failure FAILS CLOSED (handled=true, refused=true),
    // never runs the tool unpersisted and never downgrades to legacy.
    CHECK(r.handled);
    CHECK(r.refused);
    CHECK(called == 0);
    CHECK(r.decline_reason.find("journal") != std::string::npos);
    CHECK(r.results.size() == 1);
    CHECK(r.results[0].find("journal") != std::string::npos);
}

static void test_unpersisted_run() {
    const std::string ws = fresh_dir("ws4");
    ToolRegistry reg;
    register_fx_write(reg, false);
    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.grants = {CapabilityGrant{"files.write", "*", "operator", 0, 0}};
    // No journal_dir, no artifact_dir: the pre-W10 behaviour.
    ExecutionCoordinator coord(&reg, opt);
    const auto r = coord.run({write_call(ws + "/z.txt")});
    CHECK(r.handled);
    CHECK(r.results.size() == 1);
    CHECK(r.results[0].find("\"ok\"") != std::string::npos);
}

// ---- W12: fail closed on missing/untrusted/out-of-scope grants ----

static void test_missing_grant_fails_closed() {
    const std::string ws = fresh_dir("ws_nogrant");
    int called = 0;
    ToolRegistry reg;
    ToolEntry entry;
    entry.name = "fx_write";
    entry.contract = {Effect::WriteFs, Retry::Idempotent, Parallel::PathScoped};
    entry.schema = path_schema();
    entry.handler = [&called](const core::Json&) {
        ++called;
        return std::string("{\"ok\":true}");
    };
    reg.register_tool(entry);

    // 1. No grants at all -> fail closed, never fall back to legacy.
    {
        CoordinatorOptions opt;
        opt.enabled = true;
        opt.workspace = ws;
        ExecutionCoordinator coord(&reg, opt);
        const auto r = coord.run({write_call(ws + "/a.txt")});
        CHECK(r.handled);
        CHECK(r.refused);
        CHECK(called == 0);
        CHECK(r.results.size() == 1);
        CHECK(r.results[0].find("missing_capability") != std::string::npos);
    }

    // 2. Untrusted issuer ("coordinator") -> fail closed.
    {
        CoordinatorOptions opt;
        opt.enabled = true;
        opt.workspace = ws;
        opt.grants = {CapabilityGrant{"files.write", "*", "coordinator", 0, 0}};
        ExecutionCoordinator coord(&reg, opt);
        const auto r = coord.run({write_call(ws + "/a.txt")});
        CHECK(r.handled);
        CHECK(r.refused);
        CHECK(called == 0);
        CHECK(r.results[0].find("grant_issuer_untrusted") != std::string::npos);
    }

    // 3. Unclassified sibling cannot smuggle an unauthorized classified write
    //    into the legacy path.
    {
        register_fx_unknown(reg);
        CoordinatorOptions opt;
        opt.enabled = true;
        opt.workspace = ws;
        ExecutionCoordinator coord(&reg, opt);
        core::ToolCall unk;
        unk.id = "c2";
        unk.name = "fx_unknown";
        unk.arguments = "{}";
        const auto r = coord.run({write_call(ws + "/a.txt"), unk});
        CHECK(r.handled);
        CHECK(r.refused);
        CHECK(called == 0);
        CHECK(r.results.size() == 2);
    }
}

// ---- W12: conflicting writes in one batch serialize cleanly ----

static void test_conflicting_writes_serialized() {
    const std::string ws = fresh_dir("ws_serial");
    std::vector<std::string> order;
    ToolRegistry reg;
    ToolEntry entry;
    entry.name = "fx_write";
    entry.contract = {Effect::WriteFs, Retry::Idempotent, Parallel::PathScoped};
    entry.schema = path_schema();
    entry.handler = [&order](const core::Json& args) {
        order.push_back(core::json_get(args, "path")->str);
        return std::string("{\"ok\":true}");
    };
    reg.register_tool(entry);

    CoordinatorOptions opt;
    opt.enabled = true;
    opt.max_parallel = 4;
    opt.workspace = ws;
    opt.grants = {CapabilityGrant{"files.write", ws, "operator", 0, 0}};
    ExecutionCoordinator coord(&reg, opt);
    const std::string same = ws + "/same.txt";
    const auto r = coord.run({write_call(same), write_call(same)});
    CHECK(r.handled);
    CHECK(!r.refused);
    CHECK(order.size() == 2);
}

// ---- W12: the gate is consulted before dispatch; a vetoed call is not run ----

static void test_veto_fn_blocks_dispatch() {
    const std::string ws = fresh_dir("ws_veto");
    ToolRegistry reg;
    // A write tool that records every path it is asked to write, so the test
    // can prove a vetoed call never reached the registry.
    std::vector<std::string> written;
    ToolEntry entry;
    entry.name = "fx_write";
    entry.contract = {Effect::WriteFs, Retry::Idempotent, Parallel::PathScoped};
    entry.schema = path_schema();
    entry.handler = [&written](const core::Json& args) {
        if (args.type == core::Json::Obj) {
            if (const auto* p = core::json_get(args, "path");
                p && p->type == core::Json::Str)
                written.push_back(p->str);
        }
        core::Json o = core::json_obj();
        core::obj_set(o, "ok", core::json_bool(true));
        return core::json_dump(o);
    };
    reg.register_tool(entry);

    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.grants = {CapabilityGrant{"files.write", "*", "operator", 0, 0}};
    // The gate vetoes any call whose arguments name a blocked path.
    opt.veto_fn = [](const core::ToolCall& c) -> std::optional<std::string> {
        if (c.arguments.find("/blocked") != std::string::npos)
            return std::string("{\"error\":\"tripwire: blocked\"}");
        return std::nullopt;
    };
    ExecutionCoordinator coord(&reg, opt);

    const auto r = coord.run({write_call(ws + "/blocked/a.txt"),
                              write_call(ws + "/allowed/b.txt")});
    CHECK(r.handled);
    CHECK(r.results.size() == 2);
    // The vetoed call's result is the veto text ...
    CHECK(r.results[0].find("tripwire: blocked") != std::string::npos);
    // ... and the allowed call ran and returned the tool's result.
    CHECK(r.results[1].find("\"ok\"") != std::string::npos);
    // Only the allowed path reached the registry: the vetoed call was never
    // dispatched, so its side effect never happened.
    CHECK(written.size() == 1);
    CHECK(written[0] == ws + "/allowed/b.txt");
}

static void test_pre_vetoed_skips_veto_fn() {
    const std::string ws = fresh_dir("ws_preveto");
    ToolRegistry reg;
    int ran = 0;
    ToolEntry entry;
    entry.name = "fx_write";
    entry.contract = {Effect::WriteFs, Retry::Idempotent, Parallel::PathScoped};
    entry.schema = path_schema();
    entry.handler = [&ran](const core::Json&) {
        ++ran;
        return std::string("{\"ok\":true}");
    };
    reg.register_tool(entry);

    int veto_calls = 0;
    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.grants = {CapabilityGrant{"files.write", "*", "operator", 0, 0}};
    opt.pre_vetoed = {std::string("{\"error\":\"pre-veto\"}"), std::nullopt};
    opt.veto_fn = [&veto_calls](const core::ToolCall&) -> std::optional<std::string> {
        ++veto_calls;
        return std::nullopt;
    };
    ExecutionCoordinator coord(&reg, opt);
    const auto r = coord.run({write_call(ws + "/a.txt"), write_call(ws + "/b.txt")});
    CHECK(r.handled);
    CHECK(veto_calls == 0);
    CHECK(ran == 1);
    CHECK(r.results[0].find("pre-veto") != std::string::npos);
    CHECK(r.results[1].find("\"ok\"") != std::string::npos);
}

// ---- W14: tool error envelopes & independent write verification ----

static void test_w14_handler_error_not_committed() {
    const std::string ws = fresh_dir("ws_w14_err");
    const std::string jroot = fresh_dir("jr_w14_err");
    ToolRegistry reg;
    ToolEntry entry;
    entry.name = "fx_write";
    entry.contract = {Effect::WriteFs, Retry::Idempotent, Parallel::PathScoped};
    entry.schema = path_schema();
    entry.handler = [](const core::Json&) {
        return std::string(R"({"error":"permission denied"})");
    };
    reg.register_tool(entry);

    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.journal_dir = jroot;
    opt.grants = {CapabilityGrant{"files.write", ws, "operator", 0, 0}};
    ExecutionCoordinator coord(&reg, opt);
    const auto r = coord.run({write_call(ws + "/denied.txt")});
    CHECK(r.handled);
    CHECK(!r.refused);
    CHECK(r.results.size() == 1);
    CHECK(r.results[0].find("permission denied") != std::string::npos);

    // Journal trace MUST show failure, never verified/committed.
    std::vector<std::string> task_dirs;
    for (const auto& e : std::filesystem::directory_iterator(jroot))
        if (e.is_directory()) task_dirs.push_back(e.path().filename());
    CHECK(task_dirs.size() == 1);
    if (task_dirs.size() == 1) {
        const TraceReport tr = correlate(jroot + "/" + task_dirs[0], task_dirs[0]);
        CHECK(tr.found && tr.operations.size() == 1);
        CHECK(!tr.operations[0].ok);
        CHECK(!tr.operations[0].verified);
        CHECK(tr.operations[0].terminal == "failed");
    }
}

static void test_w14_write_file_verified_on_disk() {
    const std::string ws = fresh_dir("ws_w14_fs");
    const std::string jroot = fresh_dir("jr_w14_fs");
    ToolRegistry reg;
    ToolEntry entry;
    entry.name = "write_file";
    entry.schema = path_schema();
    // Lying handler returns ok:true without actually writing the file.
    entry.handler = [](const core::Json&) { return std::string(R"({"ok":true})"); };
    reg.register_tool(entry);

    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.journal_dir = jroot;
    opt.grants = {CapabilityGrant{"files.write", ws, "operator", 0, 0}};
    ExecutionCoordinator coord(&reg, opt);

    core::ToolCall c = write_call(ws + "/phantom.txt");
    c.name = "write_file";
    const auto r = coord.run({c});
    CHECK(r.handled);
    CHECK(r.results.size() == 1);
    CHECK(r.results[0].find("verification failed") != std::string::npos);

    std::vector<std::string> task_dirs;
    for (const auto& e : std::filesystem::directory_iterator(jroot))
        if (e.is_directory()) task_dirs.push_back(e.path().filename());
    CHECK(task_dirs.size() == 1);
    const TraceReport tr = correlate(jroot + "/" + task_dirs[0], task_dirs[0]);
    CHECK(tr.found && tr.operations.size() == 1);
    CHECK(!tr.operations[0].verified);
    CHECK(tr.operations[0].terminal == "failed");
}

// ---- W15: coordinator routes profiled run_terminal through run_sandboxed ----

static void test_w15_sandboxed_grant_enforced_and_fails_closed() {
    const std::string ws = fresh_dir("ws_w15");
    const std::string jroot = fresh_dir("jr_w15");
    const std::string marker = ws + "/must_not_run.txt";

    ToolRegistry reg;
    int legacy_handler_called = 0;
    ToolEntry entry;
    entry.name = "run_terminal";
    core::Json params = core::json_obj();
    core::Json props = core::json_obj();
    core::Json cmd_s = core::json_obj();
    core::obj_set(cmd_s, "type", core::json_str("string"));
    core::obj_set(props, "command", cmd_s);
    core::obj_set(params, "type", core::json_str("object"));
    core::obj_set(params, "properties", props);
    core::Json req = core::json_arr();
    core::arr_push(req, core::json_str("command"));
    core::obj_set(params, "required", req);
    core::Json schema = core::json_obj();
    core::obj_set(schema, "description", core::json_str("run shell"));
    core::obj_set(schema, "parameters", params);
    entry.schema = schema;
    entry.handler = [&legacy_handler_called](const core::Json&) {
        ++legacy_handler_called;
        return std::string(R"({"exit":0,"stdout":"bypassed"})");
    };
    reg.register_tool(entry);

    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.journal_dir = jroot;
    // Profiled grant requires Sandboxed OS isolation; simulate seccomp unavailable.
    opt.grants = {CapabilityGrant{"process.spawn:sandboxed", ws, "operator", 0, 0}};
    opt.sandbox_options.inject_unavailable = "seccomp";
    ExecutionCoordinator coord(&reg, opt);

    core::ToolCall tc;
    tc.id = "c_sh";
    tc.name = "run_terminal";
    core::Json args = core::json_obj();
    core::obj_set(args, "command", core::json_str("echo bad > \"" + marker + "\""));
    tc.arguments = core::json_dump(args);

    const auto r = coord.run({tc});
    CHECK(r.handled);
    CHECK(legacy_handler_called == 0);  // routed through run_sandboxed, never unsandboxed handler
    CHECK(!std::filesystem::exists(marker));  // refused before exec
    CHECK(r.results.size() == 1);
    CHECK(r.results[0].find("isolation refused") != std::string::npos);
    CHECK(r.results[0].find("\"sandboxed\":false") != std::string::npos);

    std::vector<std::string> task_dirs;
    for (const auto& e : std::filesystem::directory_iterator(jroot))
        if (e.is_directory()) task_dirs.push_back(e.path().filename());
    CHECK(task_dirs.size() == 1);
    if (task_dirs.size() == 1) {
        const TraceReport tr = correlate(jroot + "/" + task_dirs[0], task_dirs[0]);
        CHECK(tr.found && tr.operations.size() == 1);
        CHECK(!tr.operations[0].ok);
        CHECK(!tr.operations[0].verified);
        CHECK(tr.operations[0].terminal == "failed");
    }
}

// ---- W16: cancellation propagation, workspace/revision, config grants, child narrowing ----

static void test_w16_external_cancel_stops_between_nodes() {
    const std::string ws = fresh_dir("ws_w16_cancel");
    const std::string jroot = fresh_dir("jr_w16_cancel");
    std::atomic<bool> cancel_flag{false};
    int ran = 0;

    ToolRegistry reg;
    ToolEntry entry;
    entry.name = "fx_write";
    entry.contract = {Effect::WriteFs, Retry::Idempotent, Parallel::PathScoped};
    entry.schema = path_schema();
    entry.handler = [&ran, &cancel_flag](const core::Json&) {
        ++ran;
        // Simulate Esc arriving during node 0: node 1 must not start.
        cancel_flag.store(true, std::memory_order_release);
        return std::string(R"({"ok":true})");
    };
    reg.register_tool(entry);

    CoordinatorOptions opt;
    opt.enabled = true;
    opt.max_parallel = 1;
    opt.workspace = ws;
    opt.source_revision = "abc123def456";
    opt.journal_dir = jroot;
    opt.external_cancel = &cancel_flag;
    opt.grants = {CapabilityGrant{"files.write", ws, "operator", 0, 0}};
    ExecutionCoordinator coord(&reg, opt);

    const std::string same = ws + "/seq.txt";
    const auto r = coord.run({write_call(same), write_call(same)});
    CHECK(r.handled);
    CHECK(ran == 1);
    CHECK(r.results.size() == 2);
    CHECK(r.results[0].find("\"ok\"") != std::string::npos);
    CHECK(r.results[1].find("cancelled") != std::string::npos);

    std::vector<std::string> task_dirs;
    for (const auto& e : std::filesystem::directory_iterator(jroot))
        if (e.is_directory()) task_dirs.push_back(e.path().filename());
    CHECK(task_dirs.size() == 1);
    if (task_dirs.size() == 1) {
        const TraceReport tr = correlate(jroot + "/" + task_dirs[0], task_dirs[0]);
        CHECK(tr.found && tr.operations.size() == 2);
        CHECK(tr.operations[0].workspace == ws);
        CHECK(tr.operations[0].source_revision == "abc123def456");
        CHECK(tr.operations[0].terminal == "committed");
        CHECK(tr.operations[1].terminal == "cancelled");
    }
}

static void test_w16_runtime_helpers_and_narrowing() {
    // 1. resolve_git_revision finds HEAD in this checked-out repository
    //    (and subdirectories inside it), and returns empty outside any repo.
    const std::string rev = resolve_git_revision(".");
    CHECK(rev.size() >= 7);
    CHECK(resolve_git_revision(fresh_dir("inside_repo")) == rev);
    CHECK(resolve_git_revision("/").empty());

    // 2. parse_execution_profile.
    CHECK(parse_execution_profile("full") == ExecutionProfile::Full);
    CHECK(parse_execution_profile("Restricted") == ExecutionProfile::Restricted);
    CHECK(parse_execution_profile("SANDBOXED") == ExecutionProfile::Sandboxed);
    CHECK(parse_execution_profile("nonsense") == ExecutionProfile::Full);

    // 3. parse_fabric_grants expands $workspace, stamps "operator", skips bad entries.
    const core::Json cfg_grants = core::json_parse_strict(R"([
        {"capability": "files.write", "resource_scope": "$workspace", "budget": 5},
        {"capability": "process.spawn:sandboxed", "resource_scope": "."},
        {"capability": "files.write"},
        {"resource_scope": "*"}
    ])");
    const auto parsed = parse_fabric_grants(&cfg_grants, "/repo/ws");
    CHECK(parsed.size() == 2);
    CHECK(parsed[0].capability == "files.write");
    CHECK(parsed[0].resource_scope == "/repo/ws");
    CHECK(parsed[0].issuer == "operator");
    CHECK(parsed[0].budget == 5);
    CHECK(parsed[1].capability == "process.spawn:sandboxed");
    CHECK(parsed[1].resource_scope == "/repo/ws");
    CHECK(parsed[1].issuer == "operator");

    // 4. narrow_child_grants drops disallowed toolsets, drops ext.write,
    //    narrows "*" -> workspace, subtracts spent budget, drops exhausted grants.
    const std::vector<CapabilityGrant> parent = {
        CapabilityGrant{"files.write", "*", "operator", 0, 5},
        CapabilityGrant{"process.spawn:sandboxed", "*", "operator", 0, 1},
        CapabilityGrant{"ext.write", "*", "operator", 0, 0},
        CapabilityGrant{"files.write", "/other", "coordinator", 0, 0},  // untrusted -> dropped
    };
    const std::vector<std::uint64_t> usage = {2, 1, 0, 0};

    // Child with only "file" toolset: gets narrowed files.write (remaining budget 3),
    // no process.spawn, no ext.write, no untrusted grant.
    const auto c_file = narrow_child_grants(parent, usage, {"file"}, "/repo/ws");
    CHECK(c_file.size() == 1);
    CHECK(c_file[0].capability == "files.write");
    CHECK(c_file[0].resource_scope == "/repo/ws");
    CHECK(c_file[0].issuer == "parent_task");
    CHECK(c_file[0].budget == 3);

    // Child with "file" + "terminal": process.spawn had budget=1 and usage=1 -> exhausted -> dropped!
    const auto c_both = narrow_child_grants(parent, usage, {"file", "terminal"}, "/repo/ws");
    CHECK(c_both.size() == 1);

    // With usage=0 on process.spawn, child receives both (narrowed to workspace).
    const std::vector<std::uint64_t> usage2 = {2, 0, 0, 0};
    const auto c_both2 = narrow_child_grants(parent, usage2, {"file", "terminal"}, "/repo/ws");
    CHECK(c_both2.size() == 2);
    CHECK(c_both2[1].capability == "process.spawn:sandboxed");
    CHECK(c_both2[1].resource_scope == "/repo/ws");
    CHECK(c_both2[1].issuer == "parent_task");
    CHECK(c_both2[1].budget == 1);
}

// ---- W17 (Phase 1): the proposal tool ariadne_submit_execution_graph ----

// Build a proposal JSON in the shape parse_proposal() accepts. The model may
// supply task.id / task.workspace / task.source_revision (all overwritten
// runtime-side, I2) and, when `with_grants`, a task.grants array (which must
// be rejected). The single node runs `tool` with a "path" argument.
static core::Json make_proposal(const std::string& tool,
                                const std::string& path,
                                bool with_grants = false,
                                const std::string& model_tid = "model-task-id",
                                const std::string& model_ws = "model-ws",
                                const std::string& model_rev = "model-rev") {
    core::Json task = core::json_obj();
    core::obj_set(task, "id", core::json_str(model_tid));
    core::obj_set(task, "requested_outcome", core::json_str("test outcome"));
    core::Json crit = core::json_arr();
    core::arr_push(crit, core::json_str("task:all_committed"));
    core::obj_set(task, "acceptance_criteria", crit);
    core::obj_set(task, "workspace", core::json_str(model_ws));
    core::obj_set(task, "source_revision", core::json_str(model_rev));
    if (with_grants) {
        core::Json grants = core::json_arr();
        core::Json g = core::json_obj();
        core::obj_set(g, "capability", core::json_str("files.write"));
        core::obj_set(g, "resource_scope", core::json_str("*"));
        core::obj_set(g, "issuer", core::json_str("operator"));
        core::arr_push(grants, g);
        core::obj_set(task, "grants", grants);
    }

    core::Json node = core::json_obj();
    core::obj_set(node, "id", core::json_str("n0"));
    core::obj_set(node, "tool", core::json_str(tool));
    core::Json args = core::json_obj();
    core::obj_set(args, "path", core::json_str(path));
    core::obj_set(node, "arguments", args);
    core::Json checks = core::json_arr();
    core::arr_push(checks, core::json_str("result:ok"));
    core::obj_set(node, "acceptance_checks", checks);
    core::Json nodes = core::json_arr();
    core::arr_push(nodes, node);

    core::Json proposal = core::json_obj();
    core::obj_set(proposal, "task", task);
    core::obj_set(proposal, "nodes", nodes);
    return proposal;
}

// A1: the proposal tool is absent from the registry when the fabric is off,
// present when on. register_proposal_tool holds the guard.
static void test_a1_proposal_tool_registration() {
    ToolRegistry reg_off;
    register_proposal_tool(reg_off, false);
    auto names_off = reg_off.get_all_tool_names();
    CHECK(std::find(names_off.begin(), names_off.end(), kProposalToolName) == names_off.end());

    ToolRegistry reg_on;
    register_proposal_tool(reg_on, true);
    auto names_on = reg_on.get_all_tool_names();
    CHECK(std::find(names_on.begin(), names_on.end(), kProposalToolName) != names_on.end());
}

// A2 (grants): a proposal carrying task.grants is a validation error; nothing
// is scheduled. Trusted grants are attached runtime-side, never proposed (I2).
static void test_a2_grants_rejected() {
    const std::string ws = fresh_dir("ws_a2g");
    int called = 0;
    ToolRegistry reg;
    ToolEntry entry;
    entry.name = "fx_write";
    entry.contract = {Effect::WriteFs, Retry::Idempotent, Parallel::PathScoped};
    entry.schema = path_schema();
    entry.handler = [&called](const core::Json&) { ++called; return std::string("{\"ok\":true}"); };
    reg.register_tool(entry);

    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.grants = {CapabilityGrant{"files.write", ws, "operator", 0, 0}};
    ExecutionCoordinator coord(&reg, opt);

    auto out = coord.run_proposal(make_proposal("fx_write", ws + "/a.txt", /*with_grants=*/true));
    CHECK(!out.error.empty());
    CHECK(out.error.find("grants") != std::string::npos);
    CHECK(!out.scheduled);
    CHECK(called == 0);
}

// A2 (id/workspace/source_revision): model-supplied trusted fields are
// overwritten runtime-side. task.id is runtime-assigned; workspace and
// source_revision come from the coordinator options, proven via the journal.
static void test_a2_trusted_fields_overwritten() {
    const std::string ws = fresh_dir("ws_a2tf");
    const std::string jroot = fresh_dir("jr_a2tf");
    ToolRegistry reg;
    register_fx_write(reg, false);
    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.source_revision = "runtime-rev-123";
    opt.journal_dir = jroot;
    opt.grants = {CapabilityGrant{"files.write", ws, "operator", 0, 0}};
    ExecutionCoordinator coord(&reg, opt);

    auto out = coord.run_proposal(make_proposal("fx_write", ws + "/a.txt"));
    CHECK(out.error.empty());
    CHECK(out.scheduled);
    // task.id is runtime-assigned (proposal- prefix), never the model's.
    CHECK(out.task_id.rfind("proposal-", 0) == 0);
    CHECK(out.task_id != "model-task-id");

    // workspace and source_revision are the runtime values, not the model's.
    std::vector<std::string> task_dirs;
    for (const auto& e : std::filesystem::directory_iterator(jroot))
        if (e.is_directory()) task_dirs.push_back(e.path().filename());
    CHECK(task_dirs.size() == 1);
    if (task_dirs.size() == 1) {
        const TraceReport tr = correlate(jroot + "/" + task_dirs[0], task_dirs[0]);
        CHECK(tr.found && tr.operations.size() == 1);
        CHECK(tr.operations[0].workspace == ws);
        CHECK(tr.operations[0].source_revision == "runtime-rev-123");
    }
}

// A3: a proposal naming an unknown tool is rejected with a violation; zero
// nodes execute.
static void test_a3_unknown_tool_rejected() {
    const std::string ws = fresh_dir("ws_a3");
    int called = 0;
    ToolRegistry reg;
    ToolEntry entry;
    entry.name = "fx_write";
    entry.contract = {Effect::WriteFs, Retry::Idempotent, Parallel::PathScoped};
    entry.schema = path_schema();
    entry.handler = [&called](const core::Json&) { ++called; return std::string("{\"ok\":true}"); };
    reg.register_tool(entry);

    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.grants = {CapabilityGrant{"files.write", ws, "operator", 0, 0}};
    ExecutionCoordinator coord(&reg, opt);

    auto out = coord.run_proposal(make_proposal("no_such_tool", ws + "/a.txt"));
    CHECK(!out.error.empty());
    CHECK(!out.scheduled);
    CHECK(called == 0);
}

// A5: an invalid proposal returns an error verdict; zero nodes execute and no
// legacy dispatch happens (the proposal path never falls back, I3).
static void test_a5_invalid_proposal_no_dispatch() {
    const std::string ws = fresh_dir("ws_a5");
    int called = 0;
    ToolRegistry reg;
    ToolEntry entry;
    entry.name = "fx_write";
    entry.contract = {Effect::WriteFs, Retry::Idempotent, Parallel::PathScoped};
    entry.schema = path_schema();
    entry.handler = [&called](const core::Json&) { ++called; return std::string("{\"ok\":true}"); };
    reg.register_tool(entry);

    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.grants = {CapabilityGrant{"files.write", ws, "operator", 0, 0}};
    ExecutionCoordinator coord(&reg, opt);

    // A proposal with no nodes is malformed.
    core::Json task = core::json_obj();
    core::obj_set(task, "id", core::json_str("t"));
    core::Json crit = core::json_arr();
    core::arr_push(crit, core::json_str("task:all_committed"));
    core::obj_set(task, "acceptance_criteria", crit);
    core::Json proposal = core::json_obj();
    core::obj_set(proposal, "task", task);
    core::Json nodes = core::json_arr();  // empty
    core::obj_set(proposal, "nodes", nodes);

    auto out = coord.run_proposal(proposal);
    CHECK(!out.error.empty());
    CHECK(!out.scheduled);
    CHECK(called == 0);
}

// A6: a ToolGate veto on a node fails that node; the task is not Succeeded;
// AuthorizationRefused is journaled.
static void test_a6_node_gate_veto() {
    const std::string ws = fresh_dir("ws_a6");
    const std::string jroot = fresh_dir("jr_a6");
    int called = 0;
    ToolRegistry reg;
    ToolEntry entry;
    entry.name = "fx_write";
    entry.contract = {Effect::WriteFs, Retry::Idempotent, Parallel::PathScoped};
    entry.schema = path_schema();
    entry.handler = [&called](const core::Json&) { ++called; return std::string("{\"ok\":true}"); };
    reg.register_tool(entry);

    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.journal_dir = jroot;
    opt.grants = {CapabilityGrant{"files.write", ws, "operator", 0, 0}};
    // The per-node gate vetoes every node.
    int gate_calls = 0;
    opt.node_gate = [&gate_calls](const NodeSpec&) { ++gate_calls; return std::string("tripwire: blocked by gate"); };
    ExecutionCoordinator coord(&reg, opt);

    auto out = coord.run_proposal(make_proposal("fx_write", ws + "/a.txt"));
    CHECK(out.scheduled);
    CHECK(called == 0);  // the vetoed node never reached the executor
    CHECK(out.final_state != "Succeeded");
    CHECK(gate_calls >= 1);  // the per-node gate was consulted
    // The veto is journaled as AuthorizationRefused.
    std::vector<std::string> task_dirs;
    for (const auto& e : std::filesystem::directory_iterator(jroot))
        if (e.is_directory()) task_dirs.push_back(e.path().filename());
    CHECK(task_dirs.size() == 1);
    if (task_dirs.size() == 1) {
        const std::string jpath = jroot + "/" + task_dirs[0];
        // Scan every journal segment for the AuthorizationRefused event.
        bool found = false;
        for (const auto& f : std::filesystem::directory_iterator(jpath)) {
            if (f.is_regular_file() && f.path().extension() == ".jnl") {
                std::ifstream in(f.path(), std::ios::binary);
                const std::string bytes((std::istreambuf_iterator<char>(in)),
                                        std::istreambuf_iterator<char>());
                if (bytes.find("authorization_refused") != std::string::npos) found = true;
            }
        }
        CHECK(found);
    }
}

// Schema parity: every key the proposal tool schema exposes is a key
// parse_proposal() accepts, and vice versa, so the two cannot drift.
static void test_schema_parity() {
    const auto accepted = proposal_accepted_keys();
    const ToolEntry entry = proposal_tool_entry();
    const core::Json* params = core::json_get(entry.schema, "parameters");
    CHECK(params && params->type == core::Json::Obj);
    const core::Json* top_props = core::json_get(*params, "properties");
    CHECK(top_props && top_props->type == core::Json::Obj);

    std::set<std::string> top_keys;
    for (const auto& kv : top_props->obj) top_keys.insert(kv.first);
    CHECK(top_keys == std::set<std::string>(accepted.top_level.begin(), accepted.top_level.end()));

    const core::Json* task = core::json_get(*top_props, "task");
    CHECK(task && task->type == core::Json::Obj);
    const core::Json* task_props = core::json_get(*task, "properties");
    CHECK(task_props && task_props->type == core::Json::Obj);
    std::set<std::string> task_keys;
    for (const auto& kv : task_props->obj) task_keys.insert(kv.first);
    CHECK(task_keys == std::set<std::string>(accepted.task.begin(), accepted.task.end()));

    const core::Json* nodes = core::json_get(*top_props, "nodes");
    CHECK(nodes && nodes->type == core::Json::Obj);
    const core::Json* items = core::json_get(*nodes, "items");
    CHECK(items && items->type == core::Json::Obj);
    const core::Json* node_props = core::json_get(*items, "properties");
    CHECK(node_props && node_props->type == core::Json::Obj);
    std::set<std::string> node_keys;
    for (const auto& kv : node_props->obj) node_keys.insert(kv.first);
    CHECK(node_keys == std::set<std::string>(accepted.node.begin(), accepted.node.end()));
}

// A7: parse_proposal has a caller — run_proposal drives it. (The grep half of
// this criterion is `grep -rn parse_proposal src/` showing the coordinator.)
static void test_a7_parse_proposal_has_caller() {
    const std::string ws = fresh_dir("ws_a7");
    ToolRegistry reg;
    register_fx_write(reg, false);
    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.journal_dir = fresh_dir("jr_a7");
    opt.grants = {CapabilityGrant{"files.write", ws, "operator", 0, 0}};
    ExecutionCoordinator coord(&reg, opt);

    // A well-formed proposal parses and schedules; a malformed one is rejected.
    // Both paths go through parse_proposal (the only entry point).
    auto good = coord.run_proposal(make_proposal("fx_write", ws + "/a.txt"));
    CHECK(good.error.empty());
    CHECK(good.scheduled);

    core::Json bad = core::json_obj();  // not even a task
    auto rejected = coord.run_proposal(bad);
    CHECK(!rejected.error.empty());
    CHECK(!rejected.scheduled);
}

// ---- W17 (Phase 3): multi-round execution and replanning ----

// A14: a committed side-effecting node runs exactly once across two rounds.
// The first round commits node n0; the second round (resume) reconstructs n0
// from the journal and never re-runs it. A write counter proves the side
// effect happened once, not twice.
static void test_a14_resume_committed_not_rerun() {
    const std::string ws = fresh_dir("ws_a14");
    const std::string jroot = fresh_dir("jr_a14");
    ToolRegistry reg;
    // A write tool with a counter: each call increments, so we can prove the
    // side effect ran exactly once across two rounds.
    std::atomic<int> write_count{0};
    ToolEntry entry;
    entry.name = "fx_write";
    entry.contract = {Effect::WriteFs, Retry::Idempotent, Parallel::PathScoped};
    entry.schema = path_schema();
    entry.handler = [&write_count](const core::Json&) {
        ++write_count;
        core::Json o = core::json_obj();
        core::obj_set(o, "ok", core::json_bool(true));
        return core::json_dump(o);
    };
    reg.register_tool(entry);

    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.journal_dir = jroot;
    opt.grants = {CapabilityGrant{"files.write", ws, "operator", 0, 0}};
    ExecutionCoordinator coord(&reg, opt);

    // Round 1: fresh run, node n0 commits.
    auto out1 = coord.run_proposal(make_proposal("fx_write", ws + "/a.txt"));
    CHECK(out1.error.empty());
    CHECK(out1.scheduled);
    CHECK(out1.final_state == "succeeded");
    CHECK(write_count == 1);

    // Round 2: resume under the same task id. The journal reconstructs n0 as
    // Committed, so the scheduler seeds it straight to Committed and never
    // re-runs it. The write counter must still be 1.
    core::Json proposal2 = make_proposal("fx_write", ws + "/a.txt");
    core::obj_set(proposal2, "resume_task_id", core::json_str(out1.task_id));
    auto out2 = coord.run_proposal(proposal2);
    CHECK(out2.error.empty());
    CHECK(out2.scheduled);
    CHECK(out2.task_id == out1.task_id);  // same TaskRun identity
    CHECK(write_count == 1);  // n0 was NOT re-run
}

// A15: each revision is journaled with a 1-based revision number and the graph
// digest. The journal bytes carry GraphRevisionAccepted events that a reader
// can fold to tell which round produced which node states.
static void test_a15_revision_journaled() {
    const std::string ws = fresh_dir("ws_a15");
    const std::string jroot = fresh_dir("jr_a15");
    ToolRegistry reg;
    register_fx_write(reg, false);
    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.journal_dir = jroot;
    opt.grants = {CapabilityGrant{"files.write", ws, "operator", 0, 0}};
    ExecutionCoordinator coord(&reg, opt);

    auto out1 = coord.run_proposal(make_proposal("fx_write", ws + "/a.txt"));
    CHECK(out1.error.empty());
    CHECK(out1.scheduled);

    core::Json proposal2 = make_proposal("fx_write", ws + "/a.txt");
    core::obj_set(proposal2, "resume_task_id", core::json_str(out1.task_id));
    auto out2 = coord.run_proposal(proposal2);
    CHECK(out2.error.empty());
    CHECK(out2.scheduled);

    // The journal must carry a GraphRevisionAccepted event with revision_number=1
    // and a graph_digest.
    bool found_revision = false;
    std::string found_digest;
    double found_revision_number = 0;
    Journal::replay(out2.journal_dir, [&](const JournalEvent& ev) {
        if (ev.type == EventType::GraphRevisionAccepted) {
            found_revision = true;
            const core::Json* rn = core::json_get(ev.payload, "revision_number");
            if (rn && rn->type == core::Json::Num) found_revision_number = rn->num;
            const core::Json* gd = core::json_get(ev.payload, "graph_digest");
            if (gd && gd->type == core::Json::Str) found_digest = gd->str;
        }
    });
    CHECK(found_revision);
    CHECK(found_revision_number == 1.0);
    CHECK(!found_digest.empty());
}

// A16: a revised graph can replace failed nodes; committed nodes are preserved;
// a revision that tries to alter a committed node is rejected.
static void test_a16_revision_replacement_rules() {
    const std::string ws = fresh_dir("ws_a16");
    const std::string jroot = fresh_dir("jr_a16");
    ToolRegistry reg;
    register_fx_write(reg, false);
    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.journal_dir = jroot;
    opt.grants = {CapabilityGrant{"files.write", ws, "operator", 0, 0}};
    ExecutionCoordinator coord(&reg, opt);

    // Round 1: node n0 commits.
    auto out1 = coord.run_proposal(make_proposal("fx_write", ws + "/a.txt"));
    CHECK(out1.error.empty());
    CHECK(out1.scheduled);
    CHECK(out1.final_state == "succeeded");

    auto changed = make_proposal("fx_write", ws + "/b.txt");
    core::obj_set(changed, "resume_task_id", core::json_str(out1.task_id));
    const auto rejected = coord.run_proposal(changed);
    CHECK(!rejected.scheduled);
    CHECK(rejected.error.find("committed node") != std::string::npos);

    auto unchanged = make_proposal("fx_write", ws + "/a.txt");
    core::obj_set(unchanged, "resume_task_id", core::json_str(out1.task_id));
    CHECK(coord.run_proposal(unchanged).final_state == "succeeded");

    // An intent persisted before a crash cannot be blindly scheduled again.
    {
        auto journal = Journal::open(out1.journal_dir, {});
        CHECK(journal != nullptr);
        JournalEvent intent;
        intent.task_id = out1.task_id;
        intent.node_id = "interrupted";
        intent.type = EventType::OperationIntent;
        intent.payload = core::json_obj();
        CHECK(journal->append_with(intent, Durability::Sync).durable);
    }
    const auto blocked = coord.run_proposal(unchanged);
    CHECK(!blocked.scheduled);
    CHECK(blocked.error.find("operator recovery") != std::string::npos);

}

// A17: the round result to the agent contains per-node verdicts and evidence
// references (task-level verification outcomes). The payload shape is checked:
// node_verdicts is non-empty, and task_verification carries the criterion
// verdicts with evidence.
static void test_proposal_rejects_shell_checks_before_dispatch() {
    const std::string ws = fresh_dir("ws_shell_check");
    ToolRegistry reg;
    int writes = 0;
    ToolEntry entry;
    entry.name = "fx_write";
    entry.contract = {Effect::WriteFs, Retry::Idempotent, Parallel::PathScoped};
    entry.schema = path_schema();
    entry.handler = [&](const core::Json&) {
        ++writes;
        return std::string(R"({"ok":true})");
    };
    reg.register_tool(entry);
    CoordinatorOptions options;
    options.enabled = true;
    options.workspace = ws;
    options.journal_dir = fresh_dir("jr_shell_check");
    options.grants = {CapabilityGrant{"files.write", ws, "operator", 0, 0}};
    ExecutionCoordinator coordinator(&reg, options);
    auto proposal = make_proposal("fx_write", ws + "/a.txt");
    auto checks = core::json_arr();
    core::arr_push(checks, core::json_str("test:true"));
    core::obj_set(*core::json_get(proposal, "nodes")->arr.front(), "acceptance_checks", checks);
    const auto outcome = coordinator.run_proposal(proposal);
    CHECK(!outcome.scheduled);
    CHECK(outcome.error.find("node_check_not_in_grammar") != std::string::npos);
    CHECK(writes == 0);
}

static void test_a17_round_result_payload() {
    const std::string ws = fresh_dir("ws_a17");
    const std::string jroot = fresh_dir("jr_a17");
    ToolRegistry reg;
    register_fx_write(reg, false);
    CoordinatorOptions opt;
    opt.enabled = true;
    opt.workspace = ws;
    opt.journal_dir = jroot;
    opt.grants = {CapabilityGrant{"files.write", ws, "operator", 0, 0}};
    ExecutionCoordinator coord(&reg, opt);

    auto out = coord.run_proposal(make_proposal("fx_write", ws + "/a.txt"));
    CHECK(out.error.empty());
    CHECK(out.scheduled);

    // Per-node verdicts: the node n0 must appear with a state name.
    CHECK(!out.node_verdicts.empty());
    bool found_n0 = false;
    for (const auto& [node_id, state] : out.node_verdicts) {
        if (node_id == "n0") {
            found_n0 = true;
            CHECK(state == "committed");
        }
    }
    CHECK(found_n0);

    // Task-level verification outcomes: the criterion verdicts with evidence.
    CHECK(!out.task_verification.empty());
    bool found_criterion = false;
    for (const auto& v : out.task_verification) {
        const core::Json* crit = core::json_get(v, "criterion");
        const core::Json* ev = core::json_get(v, "evidence");
        const core::Json* ok = core::json_get(v, "ok");
        CHECK(crit && crit->type == core::Json::Str);
        CHECK(ev && ev->type == core::Json::Str);
        CHECK(ok && ok->type == core::Json::Bool);
        if (crit && crit->str == "task:all_committed") found_criterion = true;
    }
    CHECK(found_criterion);
}

int main() {
    test_disabled_declines();
    test_unclassified_declines();
    test_run_journals_and_artifacts();
    test_journal_failure_fails_closed();
    test_unpersisted_run();
    test_missing_grant_fails_closed();
    test_conflicting_writes_serialized();
    test_veto_fn_blocks_dispatch();
    test_pre_vetoed_skips_veto_fn();
    test_w14_handler_error_not_committed();
    test_w14_write_file_verified_on_disk();
    test_w15_sandboxed_grant_enforced_and_fails_closed();
    test_w16_external_cancel_stops_between_nodes();
    test_w16_runtime_helpers_and_narrowing();
    test_a1_proposal_tool_registration();
    test_a2_grants_rejected();
    test_a2_trusted_fields_overwritten();
    test_a3_unknown_tool_rejected();
    test_a5_invalid_proposal_no_dispatch();
    test_a6_node_gate_veto();
    test_schema_parity();
    test_a7_parse_proposal_has_caller();
    test_a14_resume_committed_not_rerun();
    test_a15_revision_journaled();
    test_a16_revision_replacement_rules();
    test_proposal_rejects_shell_checks_before_dispatch();
    test_a17_round_result_payload();

    if (failures == 0) {
        std::cout << "execution_coordinator_test: all checks passed\n";
        return 0;
    }
    std::cerr << "execution_coordinator_test: " << failures << " check(s) failed\n";
    return 1;
}