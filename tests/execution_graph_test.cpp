// tests/execution_graph_test.cpp — W4: the execution graph model and its
// validator. The gate: no graph executes without passing validation, a model
// proposal cannot author effect/retry/capability metadata, conflicting writes
// cannot run beside each other unordered, and the graph digest is deterministic.
#include "dd/execution/graph.hpp"
#include "dd/execution/validate.hpp"
#include "dd/tools/registry.hpp"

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
#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            ++failures; \
            std::cerr << "FAIL: " #cond "\n"; \
        } \
    } while (0)

// Json is built with the mutating builders; these keep the literals readable.
static core::Json mk_obj(std::initializer_list<std::pair<const char*, core::Json>> kv) {
    core::Json o = core::json_obj();
    for (const auto& e : kv) core::obj_set(o, e.first, e.second);
    return o;
}

static core::Json mk_arr(std::initializer_list<core::Json> es) {
    core::Json a = core::json_arr();
    for (const auto& e : es) core::arr_push(a, e);
    return a;
}

static core::Json schema_of(const char* params_json) {
    return mk_obj({{"description", core::json_str("d")},
                   {"parameters", core::json_parse_strict(params_json)}});
}

// A classified fake tool: the registry keeps the declared contract for any
// name the built-in inventory does not know.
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
    register_fake(reg, "fx_read", Effect::Read, Retry::Safe, Parallel::PathScoped, path_schema);
    register_fake(reg, "fx_write", Effect::WriteFs, Retry::Idempotent, Parallel::PathScoped,
                  path_schema);
    register_fake(reg, "fx_shell", Effect::Process, Retry::Never, Parallel::Exclusive,
                  R"({"type":"object","properties":{"command":{"type":"string"}},"required":["command"]})");
    // An MCP-style tool: no contract declared, and the inventory does not
    // know the name, so it stays Unknown in every axis.
    register_fake(reg, "fx_mcp", Effect::Unknown, Retry::Unknown, Parallel::Unknown, "{}");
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
    g.task.budget.max_parallel = 2;
    g.task.budget.max_retries = 1;
    // W12: scope "*" — these tests pin capability coverage, cycle detection
    // and budget limits, not scope coverage (which has its own tests below).
    g.task.grants = {CapabilityGrant{"files.write", "*", "operator", 0, 0}};
    return g;
}

static NodeSpec write_node(const char* id, const char* path,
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

static bool has_code(const Acceptance& acc, const char* code) {
    for (const auto& v : acc.violations)
        if (v.code == code) return true;
    return false;
}

// ---- acceptance: the happy path and the resolution it performs ----

static void test_valid_graph() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    g.nodes.push_back(write_node("n1", "/home/alca/proj/out.txt"));
    Acceptance acc = accept_graph(g, reg);
    CHECK(acc.ok);
    CHECK(acc.violations.empty());
    CHECK(acc.graph.has_value());
    CHECK(acc.graph->digest.size() == 64);
    for (char c : acc.graph->digest)
        CHECK((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
    CHECK(acc.graph->nodes.size() == 1);
    // The resolved contract comes from the registry, not the proposal.
    CHECK(acc.graph->nodes[0].contract.effect == Effect::WriteFs);
    CHECK(acc.graph->nodes[0].contract.retry == Retry::Idempotent);
    CHECK(acc.graph->nodes[0].required_capabilities.size() == 1);
    CHECK(acc.graph->nodes[0].required_capabilities[0] == "files.write");
}

// ---- structural rejection ----

static void test_cycle() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    g.nodes.push_back(write_node("a", "/tmp/a", {"b"}));
    g.nodes.push_back(write_node("b", "/tmp/b", {"a"}));
    Acceptance acc = accept_graph(g, reg);
    CHECK(!acc.ok);
    CHECK(!acc.graph.has_value());
    CHECK(has_code(acc, "cycle"));
}

static void test_self_edge() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    g.nodes.push_back(write_node("a", "/tmp/a", {"a"}));
    Acceptance acc = accept_graph(g, reg);
    CHECK(!acc.ok);
    CHECK(has_code(acc, "self_edge"));
}

static void test_unknown_dependency() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    g.nodes.push_back(write_node("a", "/tmp/a", {"ghost"}));
    Acceptance acc = accept_graph(g, reg);
    CHECK(!acc.ok);
    CHECK(has_code(acc, "unknown_dependency"));
}

static void test_duplicate_id() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    g.nodes.push_back(write_node("a", "/tmp/a"));
    g.nodes.push_back(write_node("a", "/tmp/b"));
    Acceptance acc = accept_graph(g, reg);
    CHECK(!acc.ok);
    CHECK(has_code(acc, "duplicate_node_id"));
}

static void test_oversize() {
    ToolRegistry reg = make_registry();
    // Too many nodes.
    {
        ExecutionGraph g = base_graph();
        for (int i = 0; i < 65; ++i)
            g.nodes.push_back(write_node(("n" + std::to_string(i)).c_str(),
                                         ("/tmp/n" + std::to_string(i)).c_str()));
        Acceptance acc = accept_graph(g, reg);
        CHECK(!acc.ok);
        CHECK(has_code(acc, "too_many_nodes"));
    }
    // Oversized node id.
    {
        ExecutionGraph g = base_graph();
        g.nodes.push_back(write_node(std::string(200, 'x').c_str(), "/tmp/a"));
        Acceptance acc = accept_graph(g, reg);
        CHECK(!acc.ok);
        CHECK(has_code(acc, "node_id_oversize"));
    }
    // Oversized arguments.
    {
        ExecutionGraph g = base_graph();
        NodeSpec n = write_node("n1", "/tmp/a");
        n.operation.arguments = mk_obj({{"path", core::json_str(std::string(70 * 1024, 'x'))}});
        g.nodes.push_back(n);
        Acceptance acc = accept_graph(g, reg);
        CHECK(!acc.ok);
        CHECK(has_code(acc, "args_oversize"));
    }
    // Empty graph.
    {
        ExecutionGraph g = base_graph();
        Acceptance acc = accept_graph(g, reg);
        CHECK(!acc.ok);
        CHECK(has_code(acc, "no_nodes"));
    }
}

// ---- contract resolution ----

static void test_unclassified_tool() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    NodeSpec n;
    n.id = "n1";
    n.operation.tool = "fx_mcp";
    n.operation.arguments = mk_obj({});
    n.acceptance_checks = {"done"};
    g.nodes.push_back(n);
    Acceptance acc = accept_graph(g, reg);
    CHECK(!acc.ok);
    CHECK(has_code(acc, "unclassified_contract"));
}

static void test_unknown_tool() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    NodeSpec n = write_node("n1", "/tmp/a");
    n.operation.tool = "no_such_tool";
    g.nodes.push_back(n);
    Acceptance acc = accept_graph(g, reg);
    CHECK(!acc.ok);
    CHECK(has_code(acc, "unknown_tool"));
}

static void test_bad_arguments() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    NodeSpec n;
    n.id = "n1";
    n.operation.tool = "fx_write";
    n.operation.arguments = mk_obj({});  // "path" is required
    n.acceptance_checks = {"done"};
    g.nodes.push_back(n);
    Acceptance acc = accept_graph(g, reg);
    CHECK(!acc.ok);
    CHECK(has_code(acc, "bad_arguments"));
}

// ---- capabilities and grants ----

static void test_missing_capability() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    g.task.grants.clear();  // no files.write grant
    g.nodes.push_back(write_node("n1", "/tmp/a"));
    Acceptance acc = accept_graph(g, reg);
    CHECK(!acc.ok);
    CHECK(has_code(acc, "missing_capability"));
}

static void test_expired_grant() {
    ToolRegistry reg = make_registry();
    ExecutionGraph g = base_graph();
    g.task.grants[0].expires_at_ns = 1000;
    g.nodes.push_back(write_node("n1", "/tmp/a"));
    // Expired by the clock: rejected.
    Acceptance acc = accept_graph(g, reg, 2000);
    CHECK(!acc.ok);
    CHECK(has_code(acc, "missing_capability"));
    // Not yet expired: accepted.
    Acceptance acc2 = accept_graph(g, reg, 500);
    CHECK(acc2.ok);
    // No clock: expiry is not enforced.
    Acceptance acc3 = accept_graph(g, reg, 0);
    CHECK(acc3.ok);
}

// ---- budgets ----

static void test_budgets() {
    ToolRegistry reg = make_registry();
    // Node budget exceeds the task's.
    {
        ExecutionGraph g = base_graph();
        NodeSpec n = write_node("n1", "/tmp/a");
        n.budget.wall_ms = 999999;
        g.nodes.push_back(n);
        Acceptance acc = accept_graph(g, reg);
        CHECK(!acc.ok);
        CHECK(has_code(acc, "budget_exceeds_task"));
    }
    // Task budget exceeds the global maximum.
    {
        ExecutionGraph g = base_graph();
        g.task.budget.wall_ms = 4000000;  // > one hour
        g.nodes.push_back(write_node("n1", "/tmp/a"));
        Acceptance acc = accept_graph(g, reg);
        CHECK(!acc.ok);
        CHECK(has_code(acc, "task_budget_exceeds_global"));
    }
}

// ---- acceptance conditions ----

static void test_acceptance_conditions() {
    ToolRegistry reg = make_registry();
    // A terminal node must carry acceptance checks.
    {
        ExecutionGraph g = base_graph();
        NodeSpec n = write_node("n1", "/tmp/a");
        n.acceptance_checks.clear();
        g.nodes.push_back(n);
        Acceptance acc = accept_graph(g, reg);
        CHECK(!acc.ok);
        CHECK(has_code(acc, "no_acceptance_check"));
    }
    // An intermediate node need not: the terminal one carries the checks.
    {
        ExecutionGraph g = base_graph();
        NodeSpec mid = write_node("mid", "/tmp/mid");
        mid.acceptance_checks.clear();
        g.nodes.push_back(mid);
        g.nodes.push_back(write_node("n1", "/tmp/a", {"mid"}));
        Acceptance acc = accept_graph(g, reg);
        CHECK(acc.ok);
    }
    // The task must declare acceptance criteria.
    {
        ExecutionGraph g = base_graph();
        g.task.acceptance_criteria.clear();
        g.nodes.push_back(write_node("n1", "/tmp/a"));
        Acceptance acc = accept_graph(g, reg);
        CHECK(!acc.ok);
        CHECK(has_code(acc, "no_acceptance_criteria"));
    }
}

// ---- inputs ----

static void test_inputs() {
    ToolRegistry reg = make_registry();
    // An input that names neither a task input nor a node.
    {
        ExecutionGraph g = base_graph();
        NodeSpec n = write_node("n1", "/tmp/a");
        n.operation.inputs = {"ghost"};
        g.nodes.push_back(n);
        Acceptance acc = accept_graph(g, reg);
        CHECK(!acc.ok);
        CHECK(has_code(acc, "unknown_input"));
    }
    // An input naming another node, and one naming a task input.
    {
        ExecutionGraph g = base_graph();
        g.task.inputs = {"seed"};
        NodeSpec mid = write_node("mid", "/tmp/mid");
        mid.operation.inputs = {"seed"};
        g.nodes.push_back(mid);
        NodeSpec n = write_node("n1", "/tmp/a", {"mid"});
        n.operation.inputs = {"mid"};
        g.nodes.push_back(n);
        Acceptance acc = accept_graph(g, reg);
        CHECK(acc.ok);
    }
}

// ---- parallel scope conflicts ----

static void test_scope_conflicts() {
    ToolRegistry reg = make_registry();
    // Two unordered writes to the same path: rejected.
    {
        ExecutionGraph g = base_graph();
        g.nodes.push_back(write_node("a", "/tmp/same"));
        g.nodes.push_back(write_node("b", "/tmp/same"));
        Acceptance acc = accept_graph(g, reg);
        CHECK(!acc.ok);
        CHECK(has_code(acc, "scope_conflict"));
    }
    // Ordered by a dependency: accepted, the writes serialise.
    {
        ExecutionGraph g = base_graph();
        g.nodes.push_back(write_node("a", "/tmp/same"));
        g.nodes.push_back(write_node("b", "/tmp/same", {"a"}));
        Acceptance acc = accept_graph(g, reg);
        CHECK(acc.ok);
    }
    // Two unordered reads of one path: accepted, reads do not race.
    {
        ExecutionGraph g = base_graph();
        NodeSpec r1;
        r1.id = "r1";
        r1.operation.tool = "fx_read";
        r1.operation.arguments = mk_obj({{"path", core::json_str("/tmp/same")}});
        r1.acceptance_checks = {"read"};
        NodeSpec r2 = r1;
        r2.id = "r2";
        g.nodes.push_back(r1);
        g.nodes.push_back(r2);
        Acceptance acc = accept_graph(g, reg);
        CHECK(acc.ok);
    }
    // An exclusive process beside an unordered write: rejected.
    {
        ExecutionGraph g = base_graph();
        g.task.grants.push_back(CapabilityGrant{"process.spawn", "*", "operator", 0, 0});
        g.nodes.push_back(write_node("a", "/tmp/a"));
        NodeSpec sh;
        sh.id = "sh";
        sh.operation.tool = "fx_shell";
        sh.operation.arguments = mk_obj({{"command", core::json_str("make test")}});
        sh.acceptance_checks = {"done"};
        g.nodes.push_back(sh);
        Acceptance acc = accept_graph(g, reg);
        CHECK(!acc.ok);
        CHECK(has_code(acc, "scope_conflict"));
    }
    // Ordered: accepted.
    {
        ExecutionGraph g = base_graph();
        g.task.grants.push_back(CapabilityGrant{"process.spawn", "*", "operator", 0, 0});
        g.nodes.push_back(write_node("a", "/tmp/a"));
        NodeSpec sh;
        sh.id = "sh";
        sh.depends_on = {"a"};
        sh.operation.tool = "fx_shell";
        sh.operation.arguments = mk_obj({{"command", core::json_str("make test")}});
        sh.acceptance_checks = {"done"};
        g.nodes.push_back(sh);
        Acceptance acc = accept_graph(g, reg);
        CHECK(acc.ok);
    }
}

// ---- digest determinism ----

static void test_digest_determinism() {
    // Same graph, argument keys inserted in a different order: same digest.
    {
        ExecutionGraph g1 = base_graph();
        NodeSpec n1 = write_node("n1", "/tmp/a");
        n1.operation.arguments =
            mk_obj({{"path", core::json_str("/tmp/a")}, {"mode", core::json_str("overwrite")}});
        g1.nodes.push_back(n1);
        ExecutionGraph g2 = base_graph();
        NodeSpec n2 = write_node("n1", "/tmp/a");
        n2.operation.arguments =
            mk_obj({{"mode", core::json_str("overwrite")}, {"path", core::json_str("/tmp/a")}});
        g2.nodes.push_back(n2);
        CHECK(graph_digest(g1) == graph_digest(g2));
    }
    // Set-valued lists in a different order: same digest. Node order itself
    // is insertion order and part of identity; the dependency list inside a
    // node is a set, so permuting it must not change the digest.
    {
        ExecutionGraph g3 = base_graph();
        g3.nodes.push_back(write_node("b", "/tmp/b", {"a", "c"}));
        ExecutionGraph g4 = base_graph();
        g4.nodes.push_back(write_node("b", "/tmp/b", {"c", "a"}));
        CHECK(graph_digest(g3) == graph_digest(g4));
    }
    // Different content: different digest.
    {
        ExecutionGraph g1 = base_graph();
        g1.nodes.push_back(write_node("n1", "/tmp/a"));
        ExecutionGraph g2 = base_graph();
        g2.nodes.push_back(write_node("n1", "/tmp/b"));
        CHECK(graph_digest(g1) != graph_digest(g2));
    }
    // canonical_json does not mutate the graph (argument key sorting is a copy).
    {
        ExecutionGraph g = base_graph();
        NodeSpec n = write_node("n1", "/tmp/a");
        n.operation.arguments = mk_obj({{"z", core::json_str("1")}, {"a", core::json_str("2")}});
        g.nodes.push_back(n);
        const std::string before = core::json_dump(g.nodes[0].operation.arguments);
        canonical_json(g);
        CHECK(core::json_dump(g.nodes[0].operation.arguments) == before);
    }
}

// ---- the model cannot author contract metadata ----

static void test_proposal_cannot_override() {
    ToolRegistry reg = make_registry();
    // The proposal carries effect/retry/parallel/capability fields. The parser
    // ignores all of them: a model cannot author contract metadata. (Grants are
    // a separate, stricter case — a proposal carrying task.grants is rejected
    // outright; see the block below.)
    const core::Json proposal = mk_obj(
        {{"task",
          mk_obj({{"id", core::json_str("t1")},
                  {"acceptance_criteria", mk_arr({core::json_str("task:all_committed")})},
                  {"capabilities", mk_arr({core::json_str("files.read")})},
                  {"budget",
                   mk_obj({{"wall_ms", core::json_num(60000)},
                           {"max_output_bytes", core::json_num(1048576)},
                           {"max_parallel", core::json_num(2)},
                           {"max_retries", core::json_num(1)}})}})},
         {"nodes",
          mk_arr({mk_obj(
              {{"id", core::json_str("n1")},
               {"tool", core::json_str("fx_write")},
               {"arguments", mk_obj({{"path", core::json_str("/home/alca/proj/out.txt")}})},
               {"acceptance_checks", mk_arr({core::json_str("result:ok")})},
               {"effect", core::json_str("Read")},
               {"retry", core::json_str("Safe")},
               {"parallel", core::json_str("Safe")},
               {"required_capabilities", mk_arr({})},
               {"capabilities", mk_arr({core::json_str("files.read")})},
               {"budget",
                mk_obj({{"wall_ms", core::json_num(1000)}})}})})}});
    std::vector<std::string> errors;
    ExecutionGraph g = parse_proposal(proposal, errors);
    CHECK(errors.empty());
    CHECK(g.nodes.size() == 1);
    // W12/W17: the proposal carried no grants, so acceptance fails closed until
    // a trusted policy authority attaches real grants.
    CHECK(g.task.grants.empty());
    Acceptance ungranted = accept_graph(g, reg);
    CHECK(!ungranted.ok);
    CHECK(has_code(ungranted, "missing_capability"));

    // Once the trusted policy attaches a grant, registry metadata still wins.
    g.task.grants = {CapabilityGrant{"files.write", "/home/alca/proj", "operator", 0, 0}};
    Acceptance acc = accept_graph(g, reg);
    CHECK(acc.ok);
    if (!acc.graph) return;
    CHECK(acc.graph->nodes[0].contract.effect == Effect::WriteFs);
    CHECK(acc.graph->nodes[0].contract.retry == Retry::Idempotent);
    CHECK(acc.graph->nodes[0].required_capabilities.size() == 1);
    CHECK(acc.graph->nodes[0].required_capabilities[0] == "files.write");

    // W17: a proposal that carries task.grants is rejected outright — the model
    // cannot mint its own capability authority, and the rejection is explicit
    // rather than a silent strip.
    {
        const core::Json with_grants = mk_obj(
            {{"task",
              mk_obj({{"id", core::json_str("t2")},
                      {"acceptance_criteria", mk_arr({core::json_str("task:all_committed")})},
                      {"grants",
                       mk_arr({mk_obj({{"capability", core::json_str("files.write")},
                                       {"resource_scope", core::json_str("*")},
                                       {"issuer", core::json_str("operator")}})})}})},
             {"nodes",
              mk_arr({mk_obj({{"id", core::json_str("n1")},
                              {"tool", core::json_str("fx_write")},
                              {"arguments", mk_obj({{"path", core::json_str("/x")}})},
                              {"acceptance_checks", mk_arr({core::json_str("result:ok")})}})})}});
        std::vector<std::string> gerr;
        ExecutionGraph gg = parse_proposal(with_grants, gerr);
        CHECK(!gerr.empty());
        CHECK(gg.task.grants.empty());
    }
}

static void test_parse_proposal_malformed() {
    std::vector<std::string> errors;
    // Root not an object.
    {
        errors.clear();
        ExecutionGraph g = parse_proposal(core::json_num(1), errors);
        CHECK(!errors.empty());
        CHECK(g.nodes.empty());
    }
    // Missing task.
    {
        errors.clear();
        ExecutionGraph g = parse_proposal(mk_obj({{"nodes", mk_arr({})}}), errors);
        CHECK(!errors.empty());
    }
    // Node without a tool.
    {
        errors.clear();
        ExecutionGraph g = parse_proposal(
            mk_obj({{"task", mk_obj({{"id", core::json_str("t1")}})},
                    {"nodes", mk_arr({mk_obj({{"id", core::json_str("n1")}})})}}),
            errors);
        CHECK(!errors.empty());
    }
    // Absurd string.
    {
        errors.clear();
        ExecutionGraph g = parse_proposal(
            mk_obj({{"task",
                     mk_obj({{"id", core::json_str(std::string(70000, 'x'))}})}}),
            errors);
        CHECK(!errors.empty());
    }
    // A well-formed minimal proposal parses clean.
    {
        errors.clear();
        ExecutionGraph g = parse_proposal(
            mk_obj({{"task",
                     mk_obj({{"id", core::json_str("t1")},
                             {"acceptance_criteria", mk_arr({core::json_str("task:all_committed")})}})},
                    {"nodes",
                     mk_arr({mk_obj({{"id", core::json_str("n1")},
                                     {"tool", core::json_str("fx_write")},
                                     {"arguments",
                                      mk_obj({{"path", core::json_str("/tmp/a")}})},
                                     {"acceptance_checks", mk_arr({core::json_str("ok")})}})})}}),
            errors);
        CHECK(errors.empty());
        CHECK(g.task.id == "t1");
        CHECK(g.nodes.size() == 1);
        CHECK(g.nodes[0].operation.tool == "fx_write");
    }
}

// ---- transition legality ----

static void test_transitions() {
    using NS = NodeState;
    using TS = TaskState;
    // The legal spine.
    CHECK(node_transition_ok(NS::Draft, NS::Ready));
    CHECK(node_transition_ok(NS::Ready, NS::Authorized));
    CHECK(node_transition_ok(NS::Authorized, NS::Running));
    CHECK(node_transition_ok(NS::Running, NS::ResultRecorded));
    CHECK(node_transition_ok(NS::ResultRecorded, NS::Verifying));
    CHECK(node_transition_ok(NS::Verifying, NS::Verified));
    CHECK(node_transition_ok(NS::Verified, NS::Committed));
    // Skipping verification is illegal.
    CHECK(!node_transition_ok(NS::ResultRecorded, NS::Verified));
    CHECK(!node_transition_ok(NS::Running, NS::Verified));
    // Terminal states are terminal.
    CHECK(!node_transition_ok(NS::Committed, NS::Running));
    CHECK(!node_transition_ok(NS::Cancelled, NS::Ready));
    // Recovery paths exist.
    CHECK(node_transition_ok(NS::Running, NS::NeedsRecovery));
    CHECK(node_transition_ok(NS::NeedsRecovery, NS::BlockedForOperator));
    CHECK(node_transition_ok(NS::Failed, NS::Cancelled));
    // The task spine.
    CHECK(task_transition_ok(TS::Proposed, TS::Validated));
    CHECK(task_transition_ok(TS::Validated, TS::Running));
    CHECK(task_transition_ok(TS::Running, TS::Verifying));
    CHECK(task_transition_ok(TS::Verifying, TS::Succeeded));
    CHECK(!task_transition_ok(TS::Running, TS::Succeeded));  // must verify first
    CHECK(!task_transition_ok(TS::Succeeded, TS::Running));
    CHECK(!task_transition_ok(TS::Failed, TS::Running));
    CHECK(task_transition_ok(TS::Partial, TS::NeedsRecovery));
    // State names are stable.
    CHECK(std::string(node_state_name(NS::Committed)) == "committed");
    CHECK(std::string(task_state_name(TS::NeedsRecovery)) == "needs_recovery");
}

// ---- W12: scope-aware coverage, issuer trust, and validation budgets ----

static void test_scope_coverage() {
    ToolRegistry reg = make_registry();
    register_fake(reg, "fx_net", Effect::Network, Retry::Safe, Parallel::Safe,
                  R"({"type":"object","properties":{"url":{"type":"string"}},"required":["url"]})");
    // Empty resource_scope fails closed (never treated as "*").
    {
        ExecutionGraph g = base_graph();
        g.task.grants[0].resource_scope.clear();
        g.nodes.push_back(write_node("n1", "/tmp/a"));
        Acceptance acc = accept_graph(g, reg);
        CHECK(!acc.ok);
        CHECK(has_code(acc, "grant_scope_missing"));
    }
    // A grant scoped to one directory does not authorize a write outside it.
    {
        ExecutionGraph g = base_graph();
        g.task.grants[0].resource_scope = "/tmp/in";
        g.nodes.push_back(write_node("n1", "/tmp/out"));
        Acceptance acc = accept_graph(g, reg);
        CHECK(!acc.ok);
        CHECK(has_code(acc, "missing_capability"));
    }
    // A grant scoped to a parent directory does authorize a write inside it.
    {
        ExecutionGraph g = base_graph();
        g.task.grants[0].resource_scope = "/tmp";
        g.nodes.push_back(write_node("n1", "/tmp/in"));
        Acceptance acc = accept_graph(g, reg);
        CHECK(acc.ok);
    }
    // Root "/" scope covers any absolute path.
    {
        ExecutionGraph g = base_graph();
        g.task.grants[0].resource_scope = "/";
        g.nodes.push_back(write_node("n1", "/tmp/in"));
        Acceptance acc = accept_graph(g, reg);
        CHECK(acc.ok);
    }
    // An exact-scope grant authorizes that exact path.
    {
        ExecutionGraph g = base_graph();
        g.task.grants[0].resource_scope = "/tmp/a";
        g.nodes.push_back(write_node("n1", "/tmp/a"));
        Acceptance acc = accept_graph(g, reg);
        CHECK(acc.ok);
    }
    // Symlink escape (live absolute, live relative, and dangling) is rejected.
    {
        namespace fs = std::filesystem;
        const char* env_tmp = std::getenv("DD_TEST_TMP");
        std::error_code ec;
        const fs::path base =
            fs::absolute(fs::path(env_tmp && *env_tmp ? env_tmp : "build/tmp") /
                         ("graph-sym-" + std::to_string(::getpid())),
                         ec);
        const fs::path ws = base / "ws";
        const fs::path outside = base / "outside";
        fs::remove_all(base, ec);
        fs::create_directories(ws, ec);
        fs::create_directories(outside, ec);
        fs::create_directory_symlink(outside, ws / "live_escape", ec);
        fs::create_directory_symlink("../outside", ws / "rel_escape", ec);
        fs::create_symlink(outside / "future_target", ws / "dangling_escape", ec);
        CHECK(!ec);
        {
            ExecutionGraph g1 = base_graph();
            g1.task.grants[0].resource_scope = ws.string();
            g1.nodes.push_back(write_node("n1", (ws / "live_escape" / "pwn.txt").c_str()));
            Acceptance acc1 = accept_graph(g1, reg);
            CHECK(!acc1.ok);
            CHECK(has_code(acc1, "missing_capability"));

            ExecutionGraph g2 = base_graph();
            g2.task.grants[0].resource_scope = ws.string();
            g2.nodes.push_back(write_node("n1", (ws / "rel_escape" / "pwn.txt").c_str()));
            Acceptance acc2 = accept_graph(g2, reg);
            CHECK(!acc2.ok);
            CHECK(has_code(acc2, "missing_capability"));

            ExecutionGraph g3 = base_graph();
            g3.task.grants[0].resource_scope = ws.string();
            g3.nodes.push_back(write_node("n1", (ws / "dangling_escape" / "pwn.txt").c_str()));
            Acceptance acc3 = accept_graph(g3, reg);
            CHECK(!acc3.ok);
            CHECK(has_code(acc3, "missing_capability"));
        }
        fs::remove_all(base, ec);
    }
    // Network endpoint scoping is enforced (not ignored when paths is empty).
    {
        ExecutionGraph g = base_graph();
        g.task.grants = {CapabilityGrant{"network.read", "api.example.com", "operator", 0, 0}};
        NodeSpec n;
        n.id = "n1";
        n.operation.tool = "fx_net";
        n.operation.arguments = mk_obj({{"url", core::json_str("https://evil.other.com/x")}});
        n.acceptance_checks = {"ok"};
        g.nodes.push_back(n);
        Acceptance bad_host = accept_graph(g, reg);
        CHECK(!bad_host.ok);
        CHECK(has_code(bad_host, "missing_capability"));

        g.nodes[0].operation.arguments =
            mk_obj({{"url", core::json_str("https://api.example.com/v1")}});
        Acceptance good_host = accept_graph(g, reg);
        CHECK(good_host.ok);
    }
    // Path-scoped process.spawn requires task.workspace to sit under the scope.
    {
        ExecutionGraph g = base_graph();
        g.task.workspace = "/home/alca/other";
        g.task.grants = {CapabilityGrant{"process.spawn", "/home/alca/proj", "operator", 0, 0}};
        NodeSpec n;
        n.id = "n1";
        n.operation.tool = "fx_shell";
        n.operation.arguments = mk_obj({{"command", core::json_str("echo hi")}});
        n.acceptance_checks = {"ok"};
        g.nodes.push_back(n);
        Acceptance wrong_ws = accept_graph(g, reg);
        CHECK(!wrong_ws.ok);
        CHECK(has_code(wrong_ws, "missing_capability"));

        g.task.workspace = "/home/alca/proj/sub";
        Acceptance ok_ws = accept_graph(g, reg);
        CHECK(ok_ws.ok);
    }
}

static void test_grant_issuer_trust() {
    ToolRegistry reg = make_registry();
    // Empty issuer is rejected.
    {
        ExecutionGraph g = base_graph();
        g.task.grants[0].issuer.clear();
        g.nodes.push_back(write_node("n1", "/tmp/a"));
        Acceptance acc = accept_graph(g, reg);
        CHECK(!acc.ok);
        CHECK(has_code(acc, "grant_issuer_missing"));
    }
    // Untrusted/self-minted issuers ("coordinator", "model") are rejected.
    for (const char* bad_issuer : {"coordinator", "model", "self", "untrusted"}) {
        ExecutionGraph g = base_graph();
        g.task.grants[0].issuer = bad_issuer;
        g.nodes.push_back(write_node("n1", "/tmp/a"));
        Acceptance acc = accept_graph(g, reg);
        CHECK(!acc.ok);
        CHECK(has_code(acc, "grant_issuer_untrusted"));
    }
    // Trusted issuers ("operator", "local_policy", "parent_task") are accepted.
    for (const char* ok_issuer : {"operator", "local_policy", "parent_task"}) {
        ExecutionGraph g = base_graph();
        g.task.grants[0].issuer = ok_issuer;
        g.nodes.push_back(write_node("n1", "/tmp/a"));
        Acceptance acc = accept_graph(g, reg);
        CHECK(acc.ok);
    }
}

static void test_grant_budget_validation() {
    ToolRegistry reg = make_registry();
    // Two write nodes against a grant budgeted for 1 operation: rejected at
    // validation time before any side effect can start.
    {
        ExecutionGraph g = base_graph();
        g.task.grants[0].budget = 1;
        g.nodes.push_back(write_node("n1", "/tmp/a"));
        g.nodes.push_back(write_node("n2", "/tmp/b", {"n1"}));
        Acceptance acc = accept_graph(g, reg);
        CHECK(!acc.ok);
        CHECK(has_code(acc, "grant_budget_exceeded"));
    }
    // Two write nodes against a grant budgeted for 2: accepted.
    {
        ExecutionGraph g = base_graph();
        g.task.grants[0].budget = 2;
        g.nodes.push_back(write_node("n1", "/tmp/a"));
        g.nodes.push_back(write_node("n2", "/tmp/b", {"n1"}));
        Acceptance acc = accept_graph(g, reg);
        CHECK(acc.ok);
    }
    // Prior consumed budget is respected at validation time too.
    {
        ExecutionGraph g = base_graph();
        g.task.grants[0].budget = 1;
        g.nodes.push_back(write_node("n1", "/tmp/a"));
        const std::vector<std::uint64_t> prior{1};
        Acceptance acc = accept_graph(g, reg, 0, &prior);
        CHECK(!acc.ok);
        CHECK(has_code(acc, "grant_budget_exceeded"));
    }
}

// ---- W17 Phase 2: task-criterion grammar ----

// Task acceptance criteria are a closed, shell-free grammar. Anything that
// looks like a command or prose is rejected structurally at validation, so a
// proposal can never smuggle a shell into the verification step.
static void test_phase2_criterion_grammar() {
    ToolRegistry reg = make_registry();

    // Shell-like / prose criteria are rejected.
    for (const char* bad : {"run make test", "build:make", "test:make test",
                            "runtime:./a.out", "invariant:command_succeeds:make test",
                            "the thing is done"}) {
        ExecutionGraph g = base_graph();
        g.task.acceptance_criteria = {bad};
        g.nodes.push_back(write_node("n1", "/home/alca/proj/out.txt"));
        Acceptance acc = accept_graph(g, reg);
        CHECK(!acc.ok);
        CHECK(has_code(acc, "criterion_not_in_grammar"));
    }

    // A result: criterion must reference a node that exists.
    {
        ExecutionGraph g = base_graph();
        g.task.acceptance_criteria = {"result:ghost:ok"};
        g.nodes.push_back(write_node("n1", "/home/alca/proj/out.txt"));
        Acceptance acc = accept_graph(g, reg);
        CHECK(!acc.ok);
        CHECK(has_code(acc, "criterion_unknown_node"));
    }

    // The shell-free grammar is accepted.
    for (const char* good : {"task:all_committed", "result:n1:ok",
                             "invariant:file_exists:/home/alca/proj/out.txt"}) {
        ExecutionGraph g = base_graph();
        g.task.acceptance_criteria = {good};
        g.nodes.push_back(write_node("n1", "/home/alca/proj/out.txt"));
        Acceptance acc = accept_graph(g, reg);
        CHECK(acc.ok);
    }
}

int main() {
    test_valid_graph();
    test_cycle();
    test_self_edge();
    test_unknown_dependency();
    test_duplicate_id();
    test_oversize();
    test_unclassified_tool();
    test_unknown_tool();
    test_bad_arguments();
    test_missing_capability();
    test_expired_grant();
    test_budgets();
    test_acceptance_conditions();
    test_inputs();
    test_scope_conflicts();
    test_digest_determinism();
    test_proposal_cannot_override();
    test_parse_proposal_malformed();
    test_transitions();
    test_scope_coverage();
    test_grant_issuer_trust();
    test_grant_budget_validation();
    test_phase2_criterion_grammar();
    if (failures) {
        std::cerr << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
