// W4 — state vocabulary, transition tables, and the canonical serialization
// the graph digest is computed over. See include/dd/execution/graph.hpp.
#include "dd/execution/graph.hpp"

#include "dd/core/sha256.hpp"

#include <algorithm>
#include <tuple>

namespace dd {
namespace execution {

const char* node_state_name(NodeState s) {
    switch (s) {
        case NodeState::Draft: return "draft";
        case NodeState::Ready: return "ready";
        case NodeState::Blocked: return "blocked";
        case NodeState::Authorized: return "authorized";
        case NodeState::Running: return "running";
        case NodeState::ResultRecorded: return "result_recorded";
        case NodeState::Verifying: return "verifying";
        case NodeState::Verified: return "verified";
        case NodeState::Committed: return "committed";
        case NodeState::Failed: return "failed";
        case NodeState::Cancelled: return "cancelled";
        case NodeState::NeedsRecovery: return "needs_recovery";
        case NodeState::BlockedForOperator: return "blocked_for_operator";
    }
    return "unknown";
}

const char* task_state_name(TaskState s) {
    switch (s) {
        case TaskState::Proposed: return "proposed";
        case TaskState::Validated: return "validated";
        case TaskState::Running: return "running";
        case TaskState::Verifying: return "verifying";
        case TaskState::Succeeded: return "succeeded";
        case TaskState::Partial: return "partial";
        case TaskState::Failed: return "failed";
        case TaskState::Cancelled: return "cancelled";
        case TaskState::BlockedForOperator: return "blocked_for_operator";
        case TaskState::NeedsRecovery: return "needs_recovery";
    }
    return "unknown";
}

namespace {

// The node state machine (masterplan §6.3). Every legal edge is listed; a
// transition not listed here is illegal and must be rejected at runtime.
//
//   Draft -> Ready | Blocked | Failed | Cancelled        (validation outcome)
//   Ready/Blocked -> Authorized | Cancelled | NeedsRecovery | BlockedForOperator
//   Authorized -> Running | Cancelled | NeedsRecovery | BlockedForOperator
//   Running -> ResultRecorded | Failed | Cancelled | NeedsRecovery
//   ResultRecorded -> Verifying | Failed | NeedsRecovery
//   Verifying -> Verified | Failed | NeedsRecovery | BlockedForOperator
//   Verified -> Committed | Failed | Cancelled | NeedsRecovery
//   Failed/BlockedForOperator -> NeedsRecovery | Cancelled   (recovery path)
//   NeedsRecovery -> BlockedForOperator | Cancelled | Failed
//   Committed | Cancelled: terminal.
bool node_transition(NodeState from, NodeState to) {
    switch (from) {
        case NodeState::Draft:
            return to == NodeState::Ready || to == NodeState::Blocked ||
                   to == NodeState::Failed || to == NodeState::Cancelled;
        case NodeState::Ready:
        case NodeState::Blocked:
            return to == NodeState::Authorized || to == NodeState::Cancelled ||
                   to == NodeState::NeedsRecovery || to == NodeState::BlockedForOperator;
        case NodeState::Authorized:
            return to == NodeState::Running || to == NodeState::Cancelled ||
                   to == NodeState::NeedsRecovery || to == NodeState::BlockedForOperator;
        case NodeState::Running:
            return to == NodeState::ResultRecorded || to == NodeState::Failed ||
                   to == NodeState::Cancelled || to == NodeState::NeedsRecovery;
        case NodeState::ResultRecorded:
            return to == NodeState::Verifying || to == NodeState::Failed ||
                   to == NodeState::NeedsRecovery;
        case NodeState::Verifying:
            return to == NodeState::Verified || to == NodeState::Failed ||
                   to == NodeState::NeedsRecovery || to == NodeState::BlockedForOperator;
        case NodeState::Verified:
            return to == NodeState::Committed || to == NodeState::Failed ||
                   to == NodeState::Cancelled || to == NodeState::NeedsRecovery;
        case NodeState::Failed:
        case NodeState::BlockedForOperator:
            // A failed or operator-blocked node is not dead: it can be
            // recovered (after the crash/ambiguity is resolved) or cancelled.
            return to == NodeState::NeedsRecovery || to == NodeState::Cancelled;
        case NodeState::NeedsRecovery:
            return to == NodeState::BlockedForOperator || to == NodeState::Cancelled ||
                   to == NodeState::Failed;
        case NodeState::Committed:
        case NodeState::Cancelled:
            return false;  // terminal
    }
    return false;
}

bool task_transition(TaskState from, TaskState to) {
    switch (from) {
        case TaskState::Proposed:
            return to == TaskState::Validated || to == TaskState::Failed ||
                   to == TaskState::Cancelled;
        case TaskState::Validated:
            return to == TaskState::Running || to == TaskState::Cancelled ||
                   to == TaskState::NeedsRecovery || to == TaskState::BlockedForOperator;
        case TaskState::Running:
            return to == TaskState::Verifying || to == TaskState::Failed ||
                   to == TaskState::Cancelled || to == TaskState::NeedsRecovery ||
                   to == TaskState::BlockedForOperator;
        case TaskState::Verifying:
            return to == TaskState::Succeeded || to == TaskState::Partial ||
                   to == TaskState::Failed || to == TaskState::Cancelled ||
                   to == TaskState::NeedsRecovery || to == TaskState::BlockedForOperator;
        case TaskState::Succeeded:
        case TaskState::Failed:
        case TaskState::Cancelled:
            return false;  // terminal
        case TaskState::Partial:
            // Some nodes committed, the rest did not: the task can be
            // finished by recovery or given up on.
            return to == TaskState::NeedsRecovery || to == TaskState::Cancelled ||
                   to == TaskState::Failed;
        case TaskState::BlockedForOperator:
        case TaskState::NeedsRecovery:
            return to == TaskState::Running || to == TaskState::Failed ||
                   to == TaskState::Cancelled;
    }
    return false;
}

}  // anon

bool node_transition_ok(NodeState from, NodeState to) { return node_transition(from, to); }
bool task_transition_ok(TaskState from, TaskState to) { return task_transition(from, to); }

namespace {

// ---- canonical serialization ----
//
// Fixed key order per record; set-valued lists sorted; object keys inside
// `arguments` sorted recursively. json_dump formats numbers deterministically
// (integral values below 1e15 as integers), so the bytes — and the digest —
// are stable across runs and machines.

core::Json sorted_copy(std::vector<std::string> v) {
    std::sort(v.begin(), v.end());
    core::Json a = core::json_arr();
    for (auto& s : v) core::arr_push(a, core::json_str(std::move(s)));
    return a;
}

core::Json budget_json(const ResourceBudget& b) {
    core::Json o = core::json_obj();
    core::obj_set(o, "max_output_bytes", core::json_num((double)b.max_output_bytes));
    core::obj_set(o, "max_parallel", core::json_num((double)b.max_parallel));
    core::obj_set(o, "max_retries", core::json_num((double)b.max_retries));
    core::obj_set(o, "wall_ms", core::json_num((double)b.wall_ms));
    return o;
}

core::Json grants_json(const std::vector<CapabilityGrant>& grants) {
    std::vector<CapabilityGrant> sorted = grants;
    std::sort(sorted.begin(), sorted.end(),
              [](const CapabilityGrant& a, const CapabilityGrant& b) {
                  return std::tie(a.capability, a.resource_scope, a.issuer, a.expires_at_ns,
                                  a.budget) <
                         std::tie(b.capability, b.resource_scope, b.issuer, b.expires_at_ns,
                                  b.budget);
              });
    core::Json a = core::json_arr();
    for (const auto& gr : sorted) {
        core::Json o = core::json_obj();
        core::obj_set(o, "budget", core::json_num((double)gr.budget));
        core::obj_set(o, "capability", core::json_str(gr.capability));
        core::obj_set(o, "expires_at_ns", core::json_num((double)gr.expires_at_ns));
        core::obj_set(o, "issuer", core::json_str(gr.issuer));
        core::obj_set(o, "resource_scope", core::json_str(gr.resource_scope));
        core::arr_push(a, o);
    }
    return a;
}

void sort_json_keys(core::Json& v) {
    if (v.type == core::Json::Obj) {
        std::sort(v.obj.begin(), v.obj.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        for (auto& [k, child] : v.obj)
            if (child) sort_json_keys(*child);
    } else if (v.type == core::Json::Arr) {
        for (auto& child : v.arr)
            if (child) sort_json_keys(*child);
    }
}

}  // anon

std::string canonical_json(const ExecutionGraph& g) {
    core::Json task = core::json_obj();
    core::obj_set(task, "acceptance_criteria", sorted_copy(g.task.acceptance_criteria));
    core::obj_set(task, "constraints", sorted_copy(g.task.constraints));
    core::obj_set(task, "budget", budget_json(g.task.budget));
    core::obj_set(task, "grants", grants_json(g.task.grants));
    core::obj_set(task, "id", core::json_str(g.task.id));
    core::obj_set(task, "inputs", sorted_copy(g.task.inputs));
    core::obj_set(task, "requested_outcome", core::json_str(g.task.requested_outcome));
    core::obj_set(task, "source_revision", core::json_str(g.task.source_revision));
    core::obj_set(task, "workspace", core::json_str(g.task.workspace));

    core::Json nodes = core::json_arr();
    for (const auto& n : g.nodes) {
        // Deep copy first: sorting keys in place would otherwise mutate the
        // caller's graph through shared children.
        core::Json args = core::json_deep_copy(n.operation.arguments);
        sort_json_keys(args);
        core::Json op = core::json_obj();
        core::obj_set(op, "arguments", args);
        core::obj_set(op, "inputs", sorted_copy(n.operation.inputs));
        core::obj_set(op, "tool", core::json_str(n.operation.tool));

        core::Json node = core::json_obj();
        core::obj_set(node, "acceptance_checks", sorted_copy(n.acceptance_checks));
        core::obj_set(node, "budget", budget_json(n.budget));
        core::obj_set(node, "depends_on", sorted_copy(n.depends_on));
        core::obj_set(node, "id", core::json_str(n.id));
        core::obj_set(node, "operation", op);
        if (n.verification) core::obj_set(node, "verification", core::json_bool(true));
        if (!n.replaces.empty()) core::obj_set(node, "replaces", core::json_str(n.replaces));
        core::arr_push(nodes, node);
    }

    core::Json root = core::json_obj();
    core::obj_set(root, "nodes", nodes);
    core::obj_set(root, "revision", core::json_str(g.revision));
    core::obj_set(root, "task", task);
    return core::json_dump(root);
}

std::string graph_digest(const ExecutionGraph& g) {
    return core::sha256_hex(canonical_json(g));
}

std::string node_digest(const NodeSpec& node) {
    ExecutionGraph graph;
    graph.nodes.push_back(node);
    return graph_digest(graph);
}

}  // namespace execution
}  // namespace dd
