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

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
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

    if (failures == 0) {
        std::cout << "execution_coordinator_test: all checks passed\n";
        return 0;
    }
    std::cerr << "execution_coordinator_test: " << failures << " check(s) failed\n";
    return 1;
}