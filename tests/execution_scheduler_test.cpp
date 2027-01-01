// tests/execution_scheduler_test.cpp — W6: the deterministic scheduler.
//
// The gate this file pins (masterplan §6.4):
//   * a node is only runnable once every dependency has Committed;
//   * the schedule is a pure function of the graph — ready set sorted by node
//     id, no work stealing, no tuning — so the same graph schedules the same;
//   * an Exclusive operation runs alone and conflicting scopes are split into
//     separate batches, and no batch exceeds the concurrency cap;
//   * serial (max_parallel=1) and parallel runs produce identical results;
//   * cancellation finishes what is in flight and cancels what has not started
//     — a node a cancel left un-run is Cancelled, never Failed, never left
//     Running;
//   * exactly one result per dispatched node, in graph order;
//   * every node transition is journaled before it is exposed.
#include "dd/execution/scheduler.hpp"
#include "dd/execution/graph.hpp"
#include "dd/execution/validate.hpp"
#include "dd/execution/journal.hpp"
#include "dd/tools/registry.hpp"
#include "dd/execution/telemetry.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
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

// ---- scratch: under $DD_TEST_TMP, one root per process, gone at exit ----

static const std::string& tmp_root() {
    static const std::string s = [] {
        const char* e = std::getenv("DD_TEST_TMP");
        return (std::filesystem::path(e && *e ? e : "build/tmp") /
                ("sched-" + std::to_string(::getpid())))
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

// ---- graph-construction helpers (mirrors the W4 graph test) ----

static core::Json mk_obj(std::initializer_list<std::pair<const char*, core::Json>> kv) {
    core::Json o = core::json_obj();
    for (const auto& e : kv) core::obj_set(o, e.first, e.second);
    return o;
}

static core::Json schema_of(const char* params_json) {
    return mk_obj({{"description", core::json_str("d")},
                   {"parameters", core::json_parse_strict(params_json)}});
}

static void register_fake(ToolRegistry& reg, const char* name, Effect e, Retry r, Parallel p,
                          const char* params_json) {
    ToolEntry entry;
    entry.name = name;
    entry.contract = {e, r, p};
    entry.schema = schema_of(params_json);
    reg.register_tool(entry);
}

static ToolRegistry make_registry() {
    ToolRegistry reg;
    const char* path_schema =
        R"({"type":"object","properties":{"path":{"type":"string"}},"required":["path"]})";
    const char* cmd_schema =
        R"({"type":"object","properties":{"command":{"type":"string"}},"required":["command"]})";
    register_fake(reg, "fx_read", Effect::Read, Retry::Safe, Parallel::PathScoped, path_schema);
    register_fake(reg, "fx_write", Effect::WriteFs, Retry::Idempotent, Parallel::PathScoped,
                  path_schema);
    register_fake(reg, "fx_shell", Effect::Process, Retry::Never, Parallel::Exclusive, cmd_schema);
    return reg;
}

static ExecutionGraph base_graph() {
    ExecutionGraph g;
    g.task.id = "t1";
    g.task.workspace = "/home/alca/proj";
    g.task.requested_outcome = "do the thing";
    g.task.acceptance_criteria = {"task:all_committed"};
    g.task.budget.wall_ms = 60000;
    g.task.budget.max_output_bytes = 1024 * 1024;
    g.task.budget.max_parallel = 8;
    g.task.budget.max_retries = 1;
    // Grants covering every effect the fake registry can declare, so the
    // scheduler's authorize_node recheck passes unless a test expires one.
    g.task.grants = {
        CapabilityGrant{"files.write", "*", "operator", 0, 0},
        CapabilityGrant{"process.spawn", "*", "operator", 0, 0},
        CapabilityGrant{"network.read", "*", "operator", 0, 0},
    };
    return g;
}

static NodeSpec write_node(const std::string& id, const std::string& path,
                           std::vector<std::string> deps = {}) {
    NodeSpec n;
    n.id = id;
    n.depends_on = std::move(deps);
    n.operation.tool = "fx_write";
    n.operation.arguments = mk_obj({{"path", core::json_str(path)}});
    n.acceptance_checks = {"result:ok"};
    n.budget.wall_ms = 1000;
    return n;
}

static NodeSpec shell_node(const std::string& id, std::vector<std::string> deps = {}) {
    NodeSpec n;
    n.id = id;
    n.depends_on = std::move(deps);
    n.operation.tool = "fx_shell";
    n.operation.arguments = mk_obj({{"command", core::json_str("true")}});
    n.acceptance_checks = {"result:ok"};
    n.budget.wall_ms = 1000;
    return n;
}

// An executor that always succeeds and records the tool it was asked to run.
struct CallLog {
    std::vector<std::string> tools;
};

static OperationExecutor ok_executor(CallLog* log) {
    return [log](const OperationSpec& op) -> OperationOutcome {
        if (log) log->tools.push_back(op.tool);
        OperationOutcome out;
        out.ok = true;
        out.result = core::json_obj();
        return out;
    };
}

// An executor that echoes the operation arguments back as the result, so two
// runs can be compared node-for-node.
static OperationExecutor echo_executor() {
    return [](const OperationSpec& op) -> OperationOutcome {
        OperationOutcome out;
        out.ok = true;
        out.result = op.arguments;
        return out;
    };
}

// Accept a graph or die trying: every scheduler test starts from a validated
// graph, because the executor must never see an unvalidated one.
static ValidatedGraph accept_or_die(const ExecutionGraph& g, const ToolRegistry& reg) {
    Acceptance acc = accept_graph(g, reg);
    if (!acc.ok) {
        std::cerr << "FATAL: accept_graph rejected the test graph:\n";
        for (const auto& v : acc.violations)
            std::cerr << "  " << v.code << ": " << v.message << "\n";
        std::abort();
    }
    return *acc.graph;
}

// ---- 1. ready selection + deterministic order ----

static void test_ready_and_order() {
    ToolRegistry reg = make_registry();

    // "b" depends on "a": b must not run until a has Committed. Three more
    // independent writes (c, d, e) exercise the ready-set re-derivation.
    ExecutionGraph g = base_graph();
    g.nodes.push_back(write_node("a", "/home/alca/proj/a"));
    g.nodes.push_back(write_node("b", "/home/alca/proj/b", {"a"}));
    g.nodes.push_back(write_node("c", "/home/alca/proj/c"));
    g.nodes.push_back(write_node("d", "/home/alca/proj/d"));
    g.nodes.push_back(write_node("e", "/home/alca/proj/e"));
    ValidatedGraph vg = accept_or_die(g, reg);

    CallLog log;
    ScheduleOptions opt;
    opt.max_parallel = 1;
    Scheduler sched(vg, nullptr, ok_executor(&log), opt);
    TaskState ts = sched.run();

    CHECK(ts == TaskState::Succeeded);
    for (const auto& st : sched.node_states()) CHECK(st == NodeState::Committed);

    // Deterministic order: the ready set is sorted by node id each pass, so a
    // is dispatched before b (its dependency) and the schedule is reproducible.
    const auto& sch = sched.schedule();
    CHECK(!sch.empty());
    int pos_a = -1, pos_b = -1;
    for (std::size_t i = 0; i < sch.size(); ++i) {
        if (sch[i].node_id == "a") pos_a = static_cast<int>(i);
        if (sch[i].node_id == "b") pos_b = static_cast<int>(i);
    }
    CHECK(pos_a >= 0 && pos_b >= 0);
    CHECK(pos_a < pos_b);
    // b was never dispatched before a committed: exactly the dependency gate.
    CHECK(log.tools.size() == g.nodes.size());
}

// ---- 2. an Exclusive operation runs alone ----

static void test_exclusive_runs_alone() {
    // accept_graph refuses an exclusive node beside an unordered mutator, so
    // this graph is assembled directly as a ValidatedGraph — the scheduler is
    // handed the resolved form it would run, and the batching must still
    // isolate the exclusive node into its own batch.
    ExecutionGraph g = base_graph();
    g.nodes.push_back(shell_node("a_shell"));
    g.nodes.push_back(write_node("b_write", "/home/alca/proj/b"));

    ValidatedGraph vg;
    vg.graph = g;
    vg.digest = "direct";

    dd::tools::ResourceScope excl_scope;
    excl_scope.resolved = true;
    excl_scope.program = "shell";
    excl_scope.exclusive = true;
    dd::tools::ResourceScope wr_scope;
    wr_scope.resolved = true;
    wr_scope.paths = {"/home/alca/proj/b"};

    ResolvedNode ra;
    ra.node_id = "a_shell";
    ra.contract = {Effect::Process, Retry::Never, Parallel::Exclusive};
    ra.required_capabilities = {"process.spawn"};
    ra.scope = excl_scope;
    ResolvedNode rb;
    rb.node_id = "b_write";
    rb.contract = {Effect::WriteFs, Retry::Idempotent, Parallel::PathScoped};
    rb.required_capabilities = {"files.write"};
    rb.scope = wr_scope;
    vg.nodes = {ra, rb};

    CallLog log;
    ScheduleOptions opt;
    opt.max_parallel = 4;  // wide cap: only exclusivity/conflict can split these
    Scheduler sched(vg, nullptr, ok_executor(&log), opt);
    TaskState ts = sched.run();

    CHECK(ts == TaskState::Succeeded);
    const auto& sch = sched.schedule();
    CHECK(sch.size() == 2);
    int batch_a = -1, batch_b = -1;
    for (const auto& sn : sch) {
        if (sn.node_id == "a_shell") batch_a = static_cast<int>(sn.batch);
        if (sn.node_id == "b_write") batch_b = static_cast<int>(sn.batch);
    }
    CHECK(batch_a >= 0 && batch_b >= 0);
    CHECK(batch_a != batch_b);  // the exclusive node ran in its own batch
}

// ---- 3. serial and parallel runs are equivalent ----

static void test_serial_parallel_equivalence() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    for (char c = 'a'; c <= 'e'; ++c) {
        g.nodes.push_back(
            write_node(std::string(1, c) + "_w", "/home/alca/proj/" + std::string(1, c)));
    }
    ValidatedGraph vg = accept_or_die(g, reg);

    ScheduleOptions serial;
    serial.max_parallel = 1;
    ScheduleOptions parallel;
    parallel.max_parallel = 4;

    std::vector<core::Json> serial_results, parallel_results;
    std::vector<NodeState> serial_states, parallel_states;
    TaskState serial_ts = TaskState::Validated, parallel_ts = TaskState::Validated;

    {
        Scheduler sched(vg, nullptr, echo_executor(), serial);
        serial_ts = sched.run();
        serial_results = sched.results();
        serial_states = sched.node_states();
    }
    {
        Scheduler sched(vg, nullptr, echo_executor(), parallel);
        parallel_ts = sched.run();
        parallel_results = sched.results();
        parallel_states = sched.node_states();
    }

    CHECK(serial_ts == TaskState::Succeeded);
    CHECK(parallel_ts == TaskState::Succeeded);
    CHECK(serial_states.size() == parallel_states.size());
    for (std::size_t i = 0; i < serial_states.size(); ++i)
        CHECK(serial_states[i] == parallel_states[i]);
    // Same graph, same executor => byte-identical results per node, whichever
    // concurrency the scheduler used.
    CHECK(serial_results.size() == parallel_results.size());
    for (std::size_t i = 0; i < serial_results.size(); ++i)
        CHECK(core::json_dump(serial_results[i]) == core::json_dump(parallel_results[i]));
}

// ---- 4. cancellation: in-flight finishes, un-started is cancelled ----

static void test_cancel_running_vs_not_started() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    // Five independent nodes; serial so the cancel lands cleanly between ops.
    for (char c = 'a'; c <= 'e'; ++c) {
        g.nodes.push_back(
            write_node(std::string(1, c) + "_w", "/home/alca/proj/" + std::string(1, c)));
    }
    ValidatedGraph vg = accept_or_die(g, reg);

    Scheduler* self = nullptr;
    int calls = 0;
    auto executor = [&](const OperationSpec&) -> OperationOutcome {
        ++calls;
        // The first operation is "in flight" when cancel lands: request it.
        if (calls == 1 && self) self->request_cancel();
        OperationOutcome out;
        out.ok = true;
        out.result = core::json_obj();
        return out;
    };

    ScheduleOptions opt;
    opt.max_parallel = 1;
    Scheduler sched(vg, nullptr, executor, opt);
    self = &sched;
    TaskState ts = sched.run();

    CHECK(ts == TaskState::Cancelled);
    CHECK(sched.cancel_requested());
    const auto& states = sched.node_states();
    CHECK(states.size() == g.nodes.size());
    std::size_t committed = 0, cancelled = 0, failed = 0, running = 0;
    for (const auto& st : states) {
        if (st == NodeState::Committed) ++committed;
        else if (st == NodeState::Cancelled) ++cancelled;
        else if (st == NodeState::Failed) ++failed;
        else if (st == NodeState::Running) ++running;
    }
    CHECK(committed == 1);   // the node that was in flight finished
    CHECK(failed == 0);      // an un-run node is never Failed
    CHECK(running == 0);     // nothing left in flight
    CHECK(cancelled + committed == g.nodes.size());
    // Only the dispatched node ran; the rest were cancelled before starting.
    CHECK(calls == 1);
}

// ---- 5. exactly one result per dispatched node ----

static void test_exactly_one_result() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    g.nodes.push_back(write_node("a", "/home/alca/proj/a"));
    g.nodes.push_back(write_node("b", "/home/alca/proj/b", {"a"}));
    ValidatedGraph vg = accept_or_die(g, reg);

    CallLog log;
    ScheduleOptions opt;
    opt.max_parallel = 1;
    Scheduler sched(vg, nullptr, ok_executor(&log), opt);
    sched.run();

    // One result slot per node; both committed nodes hold one.
    CHECK(sched.results().size() == 2);
    for (const auto& r : sched.results()) CHECK(r.type == core::Json::Obj);
    // The executor ran each node exactly once.
    CHECK(log.tools.size() == 2);
}

// ---- 6. every transition is journaled before it is exposed ----

static void test_journal_records_transitions() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    g.nodes.push_back(write_node("a", "/home/alca/proj/a"));
    g.nodes.push_back(write_node("b", "/home/alca/proj/b", {"a"}));

    const std::string dir = fresh_dir("sched-journal");
    std::string err;
    JournalOptions jopt;
    std::unique_ptr<Journal> jnl = Journal::open(dir, jopt, &err);
    CHECK(jnl != nullptr);
    if (!jnl) return;

    ValidatedGraph vg = accept_or_die(g, reg);
    CallLog log;
    ScheduleOptions opt;
    opt.max_parallel = 1;
    {
        Scheduler sched(vg, jnl.get(), ok_executor(&log), opt);
        sched.run();
    }
    jnl->sync();

    // Replay the journal and confirm the transition vocabulary is present:
    // task + graph events, per-node authorization, intent before result,
    // result before commit, and the task terminal record.
    std::vector<EventType> seen;
    std::vector<std::string> node_order;
    Journal::replay(dir, [&](const JournalEvent& ev) {
        seen.push_back(ev.type);
        if (!ev.node_id.empty()) node_order.push_back(ev.node_id);
    });

    auto has = [&](EventType t) {
        return std::find(seen.begin(), seen.end(), t) != seen.end();
    };
    CHECK(has(EventType::TaskCreated));
    CHECK(has(EventType::GraphValidated));
    CHECK(has(EventType::NodeAuthorized));
    CHECK(has(EventType::OperationIntent));
    CHECK(has(EventType::OperationResult));
    CHECK(has(EventType::NodeCommitted));
    CHECK(has(EventType::TaskTerminal));
    // Both nodes were journaled.
    CHECK(std::find(node_order.begin(), node_order.end(), "a") != node_order.end());
    CHECK(std::find(node_order.begin(), node_order.end(), "b") != node_order.end());
}

// ---- 7. an expired grant stops the node before the side effect ----

static void test_capability_refused_blocks_node() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    g.nodes.push_back(write_node("a", "/home/alca/proj/a"));

    // Expire the files.write grant. accept_graph is called with now_ns=0, so
    // it does not check expiry; the scheduler's authorize_node uses the real
    // clock and refuses the node immediately before the operation.
    g.task.grants[0].expires_at_ns = 1;  // epoch+1ns: always expired

    ValidatedGraph vg = accept_or_die(g, reg);

    CallLog log;
    ScheduleOptions opt;
    opt.max_parallel = 1;
    Scheduler sched(vg, nullptr, ok_executor(&log), opt);
    TaskState ts = sched.run();

    CHECK(log.tools.empty());  // the executor was never called
    CHECK(ts != TaskState::Succeeded);
    CHECK(sched.node_states()[0] == NodeState::BlockedForOperator);
}

// ---- W12: a bounded grant authorizes at most `budget` operations ----

static void test_grant_budget_enforced() {
    ToolRegistry reg = make_registry();
    // 1. Pre-consumed budget enforced immediately before node dispatch:
    // the graph is validated against budget=2 (2 nodes), but external usage
    // already spent 1 unit before the scheduler runs, so node a commits and
    // node b is refused before its side effect.
    {
        ExecutionGraph g = base_graph();
        g.task.grants[0].budget = 2;
        g.nodes.push_back(write_node("a", "/home/alca/proj/a"));
        g.nodes.push_back(write_node("b", "/home/alca/proj/b", {"a"}));

        ValidatedGraph vg = accept_or_die(g, reg);
        std::vector<std::uint64_t> usage(g.task.grants.size(), 0);
        usage[0] = 1;

        CallLog log;
        ScheduleOptions opt;
        opt.max_parallel = 1;
        opt.grant_usage = &usage;
        Scheduler sched(vg, nullptr, ok_executor(&log), opt);
        TaskState ts = sched.run();

        CHECK(log.tools.size() == 1);
        CHECK(ts != TaskState::Succeeded);
        CHECK(sched.node_states()[0] == NodeState::Committed);
        CHECK(sched.node_states()[1] == NodeState::BlockedForOperator);
        CHECK(usage[0] == 2);
        // The refused node carries an explicit authorization error, not empty.
        const std::string r1 = core::json_dump(sched.results()[1]);
        CHECK(r1.find("authorization refused") != std::string::npos);
        CHECK(r1.find("budget") != std::string::npos);
    }

    // 2. Shared grant usage persists across sequential Scheduler runs.
    {
        ExecutionGraph g = base_graph();
        g.task.grants[0].budget = 1;
        g.nodes.push_back(write_node("a", "/home/alca/proj/a"));
        ValidatedGraph vg = accept_or_die(g, reg);
        std::vector<std::uint64_t> usage(g.task.grants.size(), 0);

        CallLog log1;
        ScheduleOptions opt;
        opt.max_parallel = 1;
        opt.grant_usage = &usage;
        Scheduler s1(vg, nullptr, ok_executor(&log1), opt);
        CHECK(s1.run() == TaskState::Succeeded);
        CHECK(log1.tools.size() == 1);
        CHECK(usage[0] == 1);

        CallLog log2;
        Scheduler s2(vg, nullptr, ok_executor(&log2), opt);
        CHECK(s2.run() != TaskState::Succeeded);
        CHECK(log2.tools.empty());
        CHECK(s2.node_states()[0] == NodeState::BlockedForOperator);
    }
}


// ---- W10: telemetry payloads, verification ids, the resource gate ----

// An executor that holds the node for a moment, so wall-clock telemetry is
// measurable and concurrency is observable.
static OperationExecutor slow_executor(std::atomic<int>* in_flight,
                                       std::atomic<int>* max_in_flight,
                                       int hold_ms) {
    return [in_flight, max_in_flight, hold_ms](const OperationSpec&) -> OperationOutcome {
        const int n = in_flight->fetch_add(1) + 1;
        int prev = max_in_flight->load();
        while (n > prev && !max_in_flight->compare_exchange_weak(prev, n)) {
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(hold_ms));
        in_flight->fetch_sub(1);
        OperationOutcome out;
        out.ok = true;
        out.result = core::json_obj();
        return out;
    };
}

static void test_w10_telemetry_payloads() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    g.nodes.push_back(write_node("a", "/home/alca/proj/a"));
    ValidatedGraph vg = accept_or_die(g, reg);

    const std::string dir = fresh_dir("sched-telem");
    std::string err;
    JournalOptions jopt;
    std::unique_ptr<Journal> jnl = Journal::open(dir, jopt, &err);
    CHECK(jnl != nullptr);
    if (!jnl) return;

    std::atomic<int> in_flight{0}, max_in_flight{0};
    ScheduleOptions opt;
    opt.max_parallel = 1;
    opt.registry_generation = 42;
    {
        Scheduler sched(vg, jnl.get(),
                        slow_executor(&in_flight, &max_in_flight, 5), opt);
        sched.run();
    }
    jnl->sync();

    std::string intent_oid;
    bool saw_intent = false, saw_result = false, saw_vs = false, saw_cp = false;
    bool saw_committed = false, saw_terminal = false;
    std::string vs_vid, cp_vid, commit_vid;
    Journal::replay(dir, [&](const JournalEvent& ev) {
        const core::Json* p;
        switch (ev.type) {
            case EventType::OperationIntent:
                saw_intent = true;
                CHECK(ev.node_id == "a");
                p = core::json_get(ev.payload, "tool");
                CHECK(p && p->str == "fx_write");
                p = core::json_get(ev.payload, "operation_id");
                CHECK(p && p->type == core::Json::Str);
                if (p) intent_oid = p->str;
                CHECK(intent_oid.rfind("a@", 0) == 0);
                p = core::json_get(ev.payload, "effect");
                CHECK(p && p->str == "write_fs");
                p = core::json_get(ev.payload, "retry");
                CHECK(p && p->str == "idempotent");
                p = core::json_get(ev.payload, "parallel");
                CHECK(p && p->str == "path_scoped");
                p = core::json_get(ev.payload, "workspace");
                CHECK(p && p->str == "/home/alca/proj");
                p = core::json_get(ev.payload, "registry_generation");
                CHECK(p && p->type == core::Json::Num && p->num == 42.0);
                p = core::json_get(ev.payload, "scope_paths");
                CHECK(p && p->type == core::Json::Arr && !p->arr.empty());
                break;
            case EventType::OperationResult:
                saw_result = true;
                p = core::json_get(ev.payload, "operation_id");
                CHECK(p && p->str == intent_oid);
                p = core::json_get(ev.payload, "result_category");
                CHECK(p && p->str == "ok");
                p = core::json_get(ev.payload, "duration_ns");
                CHECK(p && p->type == core::Json::Num && p->num > 0.0);
                p = core::json_get(ev.payload, "result_bytes");
                CHECK(p && p->type == core::Json::Num && p->num >= 2.0);
                break;
            case EventType::VerificationStarted:
                // W17 Phase 2 adds a task-level VerificationStarted (node_id
                // empty); this W10 test pins the NODE-level walk, so scope to
                // the node's own event.
                if (ev.node_id == "a") {
                    saw_vs = true;
                    p = core::json_get(ev.payload, "verification_id");
                    CHECK(p && p->type == core::Json::Str);
                    if (p) vs_vid = p->str;
                }
                break;
            case EventType::CheckPassed:
                if (ev.node_id == "a") {
                    saw_cp = true;
                    p = core::json_get(ev.payload, "verification_id");
                    CHECK(p && p->type == core::Json::Str);
                    if (p) cp_vid = p->str;
                    p = core::json_get(ev.payload, "verifier");
                    CHECK(p && p->str == "commit_gate");
                    p = core::json_get(ev.payload, "evidence");
                    CHECK(p && p->type == core::Json::Arr && !p->arr.empty());
                }
                break;
            case EventType::NodeCommitted:
                saw_committed = true;
                p = core::json_get(ev.payload, "operation_id");
                CHECK(p && p->str == intent_oid);
                p = core::json_get(ev.payload, "verification_id");
                CHECK(p && p->type == core::Json::Str);
                if (p) commit_vid = p->str;
                break;
            case EventType::TaskTerminal: {
                saw_terminal = true;
                p = core::json_get(ev.payload, "committed");
                CHECK(p && p->type == core::Json::Num && p->num == 1.0);
                p = core::json_get(ev.payload, "total");
                CHECK(p && p->type == core::Json::Num && p->num == 1.0);
                p = core::json_get(ev.payload, "concurrency_cap");
                CHECK(p && p->type == core::Json::Num && p->num == 1.0);
                p = core::json_get(ev.payload, "throttled_batches");
                CHECK(p && p->type == core::Json::Num && p->num == 0.0);
                p = core::json_get(ev.payload, "throttle_reasons");
                CHECK(p && p->type == core::Json::Arr && p->arr.empty());
                // The W5 reconstruction fold advances the task only when the
                // terminal record names its state.
                p = core::json_get(ev.payload, "state");
                CHECK(p && p->type == core::Json::Str && p->str == "succeeded");
                break;
            }
            default:
                break;
        }
    });

    CHECK(saw_intent && saw_result && saw_vs && saw_cp && saw_committed && saw_terminal);
    // The verification walk stamps one id across started/passed/committed.
    CHECK(vs_vid == intent_oid + ":v");
    CHECK(cp_vid == vs_vid);
    CHECK(commit_vid == vs_vid);
}

static void test_resource_gate_clamps() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    g.nodes.push_back(write_node("a", "/home/alca/proj/a"));
    g.nodes.push_back(write_node("b", "/home/alca/proj/b"));
    g.nodes.push_back(write_node("c", "/home/alca/proj/c"));
    ValidatedGraph vg = accept_or_die(g, reg);

    auto run_with = [&](double mem_mb, std::uint32_t cap, int* throttled_out,
                        std::atomic<int>* max_in_flight_out) {
        const std::string dir = fresh_dir("sched-gate");
        std::string err;
        JournalOptions jopt;
        std::unique_ptr<Journal> jnl = Journal::open(dir, jopt, &err);
        if (!jnl) return false;
        std::atomic<int> in_flight{0};
        ScheduleOptions opt;
        opt.max_parallel = cap;
        opt.gate.enabled = true;
        opt.gate.min_parallel = 1;
        opt.gate.mem_available_floor_mb = 100000.0;
        opt.gate.sampler = [mem_mb] {
            ResourceSnapshot s;
            s.ok = true;
            s.mem_available_mb = mem_mb;
            return s;
        };
        {
            Scheduler sched(vg, jnl.get(),
                            slow_executor(&in_flight, max_in_flight_out, 20), opt);
            sched.run();
        }
        jnl->sync();
        int throttled = -1;
        Journal::replay(dir, [&](const JournalEvent& ev) {
            if (ev.type == EventType::TaskTerminal) {
                if (const core::Json* p = core::json_get(ev.payload, "throttled_batches");
                    p && p->type == core::Json::Num)
                    throttled = static_cast<int>(p->num);
            }
        });
        *throttled_out = throttled;
        return true;
    };

    // Memory below the floor: the batch is clamped to min_parallel, and the
    // terminal record says the throttle happened.
    std::atomic<int> max1{0};
    int throttled1 = -1;
    CHECK(run_with(10.0, 4, &throttled1, &max1));
    CHECK(max1.load() == 1);  // clamped to serial despite cap 4
    CHECK(throttled1 >= 1);

    // Memory above the floor: the gate never widens and never throttles; the
    // three independent nodes run beside each other up to the cap.
    std::atomic<int> max2{0};
    int throttled2 = -1;
    CHECK(run_with(100000.0, 4, &throttled2, &max2));
    CHECK(throttled2 == 0);
    CHECK(max2.load() >= 2);
}

// ---- W13: durable-before-effect barrier and storage fault injection ----

static void test_w13_durable_intent_before_effect() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    g.nodes.push_back(write_node("w1", "/home/alca/proj/out.txt"));
    ValidatedGraph vg = accept_or_die(g, reg);

    const std::string dir = fresh_dir("w13_barrier");
    JournalOptions jopt;
    jopt.sync_records = 256;  // default buffered policy: ONLY explicit Sync syncs
    std::string err;
    auto jnl = Journal::open(dir, jopt, &err);
    CHECK(jnl != nullptr);
    if (!jnl) return;

    bool intent_durable_before_exec = false;
    std::uint64_t syncs_at_exec = 0;
    OperationExecutor exec = [&](const OperationSpec&) -> OperationOutcome {
        syncs_at_exec = jnl->counters().syncs;
        Journal::replay(dir, [&](const JournalEvent& ev) {
            if (ev.type == EventType::OperationIntent && ev.node_id == "w1")
                intent_durable_before_exec = true;
        });
        OperationOutcome out;
        out.ok = true;
        out.result = mk_obj({{"ok", core::json_bool(true)}});
        return out;
    };

    ScheduleOptions opt;
    opt.max_parallel = 1;
    Scheduler sched(vg, jnl.get(), exec, opt);
    CHECK(sched.run() == TaskState::Succeeded);
    CHECK(syncs_at_exec >= 1);
    CHECK(intent_durable_before_exec);
}

static void test_w13_intent_faults_block_side_effect() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    g.nodes.push_back(write_node("w1", "/home/alca/proj/out.txt"));
    ValidatedGraph vg = accept_or_die(g, reg);

    // 1. fdatasync fails (EIO) on OperationIntent -> side effect NEVER runs!
    {
        const std::string dir = fresh_dir("w13_intent_sync_eio");
        JournalOptions jopt;
        jopt.sync_fn = [](int) -> int { return EIO; };
        std::string err;
        auto jnl = Journal::open(dir, jopt, &err);
        CHECK(jnl != nullptr);
        if (!jnl) return;

        CallLog log;
        ScheduleOptions opt;
        opt.max_parallel = 1;
        Scheduler sched(vg, jnl.get(), ok_executor(&log), opt);
        const TaskState ts = sched.run();
        CHECK(log.tools.empty());
        CHECK(ts == TaskState::BlockedForOperator);
        CHECK(sched.node_states()[0] == NodeState::BlockedForOperator);
        CHECK(core::json_dump(sched.results()[0]).find("operation_intent") != std::string::npos);
    }

    // 2. write fails (ENOSPC) on OperationIntent (4th append: TaskCreated,
    //    GraphValidated, NodeAuthorized, OperationIntent) -> side effect NEVER runs!
    {
        const std::string dir = fresh_dir("w13_intent_write_enospc");
        int writes_seen = 0;
        JournalOptions jopt;
        jopt.write_fn = [&writes_seen](int fd, const void* buf, std::size_t len) -> int {
            if (++writes_seen == 4) return ENOSPC;
            const char* p = static_cast<const char*>(buf);
            std::size_t rem = len;
            while (rem > 0) {
                ssize_t w = ::write(fd, p, rem);
                if (w < 0) return errno;
                p += w;
                rem -= static_cast<std::size_t>(w);
            }
            return 0;
        };
        std::string err;
        auto jnl = Journal::open(dir, jopt, &err);
        CHECK(jnl != nullptr);
        if (!jnl) return;

        CallLog log;
        ScheduleOptions opt;
        opt.max_parallel = 1;
        Scheduler sched(vg, jnl.get(), ok_executor(&log), opt);
        const TaskState ts = sched.run();
        CHECK(log.tools.empty());
        CHECK(ts == TaskState::BlockedForOperator);
        CHECK(sched.node_states()[0] == NodeState::BlockedForOperator);
    }
}

static void test_w13_result_sync_failure_marks_needs_recovery() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    g.nodes.push_back(write_node("w1", "/home/alca/proj/out.txt"));
    ValidatedGraph vg = accept_or_die(g, reg);

    const std::string dir = fresh_dir("w13_result_sync_eio");
    int sync_calls = 0;
    JournalOptions jopt;
    // Allow sync #1 (OperationIntent) so the side effect runs, then fail sync #2
    // (OperationResult) with EIO: node MUST enter NeedsRecovery, never Committed.
    jopt.sync_fn = [&sync_calls](int fd) -> int {
        if (++sync_calls >= 2) return EIO;
        return ::fdatasync(fd) == 0 ? 0 : errno;
    };
    std::string err;
    auto jnl = Journal::open(dir, jopt, &err);
    CHECK(jnl != nullptr);
    if (!jnl) return;

    CallLog log;
    ScheduleOptions opt;
    opt.max_parallel = 1;
    Scheduler sched(vg, jnl.get(), ok_executor(&log), opt);
    const TaskState ts = sched.run();
    CHECK(log.tools.size() == 1);  // side effect ran after durable intent
    CHECK(sched.node_states()[0] == NodeState::NeedsRecovery);
    CHECK(ts == TaskState::NeedsRecovery);
    CHECK(core::json_dump(sched.results()[0]).find("needs_recovery") != std::string::npos);
}

// ---- W14: honest outcomes and real commit verification ----

static void test_w14_tool_error_envelope_never_commits() {
    ToolRegistry reg = make_registry();
    const char* envelopes[] = {
        R"({"error":"permission denied"})",
        R"({"ok":false,"detail":"failed"})",
        R"({"cmd":"make","exit":2,"stdout":"compiler error"})",
    };
    for (const char* env_json : envelopes) {
        ExecutionGraph g = base_graph();
        g.nodes.push_back(write_node("w1", "/home/alca/proj/out.txt"));
        ValidatedGraph vg = accept_or_die(g, reg);

        const std::string dir = fresh_dir("w14_err_env");
        std::string err;
        auto jnl = Journal::open(dir, JournalOptions{}, &err);
        CHECK(jnl != nullptr);

        OperationExecutor exec = [env_json](const OperationSpec&) -> OperationOutcome {
            OperationOutcome out;
            out.ok = true;
            out.dispatch = DispatchStatus::Ok;
            out.tool = ToolStatus::Ok;
            out.result = core::json_parse_strict(env_json);
            return out;
        };

        ScheduleOptions opt;
        opt.max_parallel = 1;
        Scheduler sched(vg, jnl.get(), exec, opt);
        const TaskState ts = sched.run();
        CHECK(ts == TaskState::Failed);
        CHECK(sched.node_states()[0] == NodeState::Failed);
        CHECK(core::json_dump(sched.results()[0]) ==
              core::json_dump(core::json_parse_strict(env_json)));

        bool saw_committed = false, saw_check_passed = false, saw_failed = false;
        Journal::replay(dir, [&](const JournalEvent& ev) {
            if (ev.type == EventType::NodeCommitted) saw_committed = true;
            if (ev.type == EventType::CheckPassed) saw_check_passed = true;
            if (ev.type == EventType::NodeFailed) saw_failed = true;
        });
        CHECK(!saw_committed);
        CHECK(!saw_check_passed);
        CHECK(saw_failed);
    }
}

static void test_w14_verification_gate_enforced() {
    ToolRegistry reg = make_registry();
    const std::string ws = fresh_dir("w14_ws");

    // 1. Failing real invariant check blocks commit even when tool succeeded.
    {
        ExecutionGraph g = base_graph();
        g.task.workspace = ws;
        NodeSpec n = write_node("w1", ws + "/never_written.txt");
        n.acceptance_checks = {"result:ok", "invariant:file_exists:never_written.txt"};
        g.nodes.push_back(n);
        ValidatedGraph vg = accept_or_die(g, reg);

        const std::string jdir = fresh_dir("w14_vfail");
        std::string err;
        auto jnl = Journal::open(jdir, JournalOptions{}, &err);
        CHECK(jnl != nullptr);

        CallLog log;
        ScheduleOptions opt;
        opt.max_parallel = 1;
        Scheduler sched(vg, jnl.get(), ok_executor(&log), opt);
        const TaskState ts = sched.run();
        CHECK(ts == TaskState::Failed);
        CHECK(sched.node_states()[0] == NodeState::Failed);

        bool saw_check_failed = false, saw_committed = false;
        Journal::replay(jdir, [&](const JournalEvent& ev) {
            if (ev.type == EventType::CheckFailed) saw_check_failed = true;
            if (ev.type == EventType::NodeCommitted) saw_committed = true;
        });
        CHECK(saw_check_failed);
        CHECK(!saw_committed);
    }

    // 2. Prose placeholder check ("looks good") fails closed instead of passing.
    {
        ExecutionGraph g = base_graph();
        g.task.workspace = ws;
        NodeSpec n = write_node("w1", ws + "/a.txt");
        n.acceptance_checks = {"looks good"};
        g.nodes.push_back(n);
        ValidatedGraph vg = accept_or_die(g, reg);

        CallLog log;
        ScheduleOptions opt;
        opt.max_parallel = 1;
        Scheduler sched(vg, nullptr, ok_executor(&log), opt);
        CHECK(sched.run() == TaskState::Failed);
        CHECK(sched.node_states()[0] == NodeState::Failed);
    }

    // 3. Independent file + runtime pattern checks pass when real output exists.
    {
        ExecutionGraph g = base_graph();
        g.task.workspace = ws;
        NodeSpec n = write_node("w1", ws + "/real.txt");
        n.acceptance_checks = {
            "result:ok",
            "invariant:file_exists:real.txt",
            "runtime:cat real.txt||verified_payload",
        };
        g.nodes.push_back(n);
        ValidatedGraph vg = accept_or_die(g, reg);

        const std::string jdir = fresh_dir("w14_vpass");
        std::string err;
        auto jnl = Journal::open(jdir, JournalOptions{}, &err);
        CHECK(jnl != nullptr);

        OperationExecutor real_writer = [&ws](const OperationSpec&) -> OperationOutcome {
            std::ofstream(ws + "/real.txt") << "verified_payload\n";
            OperationOutcome out;
            out.ok = true;
            out.dispatch = DispatchStatus::Ok;
            out.tool = ToolStatus::Ok;
            out.result = mk_obj({{"ok", core::json_bool(true)}});
            return out;
        };

        ScheduleOptions opt;
        opt.max_parallel = 1;
        Scheduler sched(vg, jnl.get(), real_writer, opt);
        CHECK(sched.run() == TaskState::Succeeded);
        CHECK(sched.node_states()[0] == NodeState::Committed);

        bool saw_commit_gate = false;
        Journal::replay(jdir, [&](const JournalEvent& ev) {
            if (ev.type == EventType::CheckPassed) {
                const core::Json* v = core::json_get(ev.payload, "verifier");
                if (v && v->type == core::Json::Str && v->str == "commit_gate")
                    saw_commit_gate = true;
            }
        });
        CHECK(saw_commit_gate);
    }
}

// ---- W17 Phase 2: task-level verification ----

// A8: a failing task criterion downgrades the task even when every node
// committed. Succeeded is reserved for fully verified tasks, so a criterion
// that does not hold can never be masked by committed nodes.
static void test_phase2_failing_criterion_not_succeeded() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    // The node commits, but this invariant names a file that does not exist,
    // so verification fails and the task may not be Succeeded.
    g.task.acceptance_criteria = {"invariant:file_exists:/w17p2/definitely-missing"};
    g.nodes.push_back(write_node("a", "/home/alca/proj/a"));
    ValidatedGraph vg = accept_or_die(g, reg);

    Scheduler sched(vg, nullptr, ok_executor(nullptr), ScheduleOptions{});
    TaskState ts = sched.run();
    CHECK(ts != TaskState::Succeeded);
    CHECK(ts == TaskState::Partial);
}

// A9: a passing criterion yields Succeeded, and the task-level verification
// walk is journaled — VerificationStarted and CheckPassed (node_id empty)
// precede TaskTerminal, stamped by the independent task verifier.
static void test_phase2_passing_criterion_journaled() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    g.task.acceptance_criteria = {"task:all_committed"};
    g.nodes.push_back(write_node("a", "/home/alca/proj/a"));
    ValidatedGraph vg = accept_or_die(g, reg);

    const std::string dir = fresh_dir("sched-p2-verify");
    std::string err;
    std::unique_ptr<Journal> jnl = Journal::open(dir, JournalOptions{}, &err);
    CHECK(jnl != nullptr);
    if (!jnl) return;

    TaskState ts;
    {
        Scheduler sched(vg, jnl.get(), ok_executor(nullptr), ScheduleOptions{});
        ts = sched.run();
    }
    jnl->sync();
    CHECK(ts == TaskState::Succeeded);

    bool saw_task_vs = false, saw_task_cp = false, saw_terminal = false;
    std::string task_verifier;
    Journal::replay(dir, [&](const JournalEvent& ev) {
        if (!ev.node_id.empty()) return;  // task-level records only
        switch (ev.type) {
            case EventType::VerificationStarted: {
                saw_task_vs = true;
                const core::Json* p = core::json_get(ev.payload, "verifier");
                if (p && p->type == core::Json::Str) task_verifier = p->str;
                break;
           }
            case EventType::CheckPassed:
                saw_task_cp = true;
                break;
            case EventType::TaskTerminal:
                saw_terminal = true;
                break;
            default:
                break;
        }
    });
    CHECK(saw_task_vs);
    CHECK(saw_task_cp);
    CHECK(saw_terminal);
    CHECK(task_verifier == "task_criteria");
}

// A11: a node used as a verification target is an ordinary node — it is
// authorized through the gate and its committed result feeds the criterion.
// There is no special "verification node" execution path.
static void test_phase2_verification_node_gated() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    g.task.acceptance_criteria = {"result:n0:ok"};
    g.nodes.push_back(write_node("n0", "/home/alca/proj/n0"));
    ValidatedGraph vg = accept_or_die(g, reg);

    Scheduler sched(vg, nullptr, ok_executor(nullptr), ScheduleOptions{});
    TaskState ts = sched.run();
    CHECK(ts == TaskState::Succeeded);
    CHECK(sched.node_states()[0] == NodeState::Committed);
}

// A13: the reconstruction fold over a journal that now carries task-level
// verification events reproduces the live terminal state, and is deterministic
// across replays (the W5 exit gate, extended to the new records).
static void test_phase2_fold_determinism() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    g.task.acceptance_criteria = {"task:all_committed"};
   g.nodes.push_back(write_node("a", "/home/alca/proj/a"));
    ValidatedGraph vg = accept_or_die(g, reg);

    const std::string dir = fresh_dir("sched-p2-fold");
    std::string err;
    std::unique_ptr<Journal> jnl = Journal::open(dir, JournalOptions{}, &err);
    CHECK(jnl != nullptr);
    if (!jnl) return;

    TaskState live;
    {
        Scheduler sched(vg, jnl.get(), ok_executor(nullptr), ScheduleOptions{});
        live = sched.run();
    }
    jnl->sync();
    CHECK(live == TaskState::Succeeded);

    Reconstruction r1 = reconstruct(dir);
    Reconstruction r2 = reconstruct(dir);
    CHECK(r1.clean);
    CHECK(r1.tasks.count("t1") == 1);
    CHECK(r1.tasks["t1"].task_state == TaskState::Succeeded);
    CHECK(r1.tasks["t1"].nodes.count("a") == 1);
    CHECK(r1.tasks["t1"].nodes.at("a").state == NodeState::Committed);
    // Determinism: a second replay agrees bit for bit.
    CHECK(r2.tasks["t1"].task_state == r1.tasks["t1"].task_state);
    CHECK(r2.tasks["t1"].nodes.at("a").state == r1.tasks["t1"].nodes.at("a").state);
}

int main() {
    test_ready_and_order();
    test_exclusive_runs_alone();
    test_serial_parallel_equivalence();
    test_cancel_running_vs_not_started();
    test_exactly_one_result();
    test_journal_records_transitions();
    test_capability_refused_blocks_node();
    test_grant_budget_enforced();
    test_w10_telemetry_payloads();
    test_resource_gate_clamps();
    test_w13_durable_intent_before_effect();
    test_w13_intent_faults_block_side_effect();
    test_w13_result_sync_failure_marks_needs_recovery();
    test_w14_tool_error_envelope_never_commits();
    test_w14_verification_gate_enforced();
    test_phase2_failing_criterion_not_succeeded();
    test_phase2_passing_criterion_journaled();
    test_phase2_verification_node_gated();
    test_phase2_fold_determinism();

    if (failures == 0) {
        std::cout << "execution_scheduler_test: all checks passed\n";
        return 0;
    }
    std::cerr << "execution_scheduler_test: " << failures << " check(s) failed\n";
    return 1;
}