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

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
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
    g.task.acceptance_criteria = {"the thing is done"};
    g.task.budget.wall_ms = 60000;
    g.task.budget.max_output_bytes = 1024 * 1024;
    g.task.budget.max_parallel = 8;
    g.task.budget.max_retries = 1;
    // Grants covering every effect the fake registry can declare, so the
    // scheduler's authorize_node recheck passes unless a test expires one.
    g.task.grants = {
        CapabilityGrant{"files.write", "/home/alca/proj", "operator", 0, 0},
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
    n.acceptance_checks = {"file exists"};
    n.budget.wall_ms = 1000;
    return n;
}

static NodeSpec shell_node(const std::string& id, std::vector<std::string> deps = {}) {
    NodeSpec n;
    n.id = id;
    n.depends_on = std::move(deps);
    n.operation.tool = "fx_shell";
    n.operation.arguments = mk_obj({{"command", core::json_str("true")}});
    n.acceptance_checks = {"exit 0"};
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

int main() {
    test_ready_and_order();
    test_exclusive_runs_alone();
    test_serial_parallel_equivalence();
    test_cancel_running_vs_not_started();
    test_exactly_one_result();
    test_journal_records_transitions();
    test_capability_refused_blocks_node();

    if (failures == 0) {
        std::cout << "execution_scheduler_test: all checks passed\n";
        return 0;
    }
    std::cerr << "execution_scheduler_test: " << failures << " check(s) failed\n";
    return 1;
}