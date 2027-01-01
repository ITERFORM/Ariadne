#pragma once
// W4 — the execution graph model: the typed graph an executor runs, the states
// a node and a task move through, and the canonical serialization the digest
// is computed over. The graph is a value type. A model may propose one, but
// effect, retry and capability metadata are resolved from the tool registry at
// acceptance time (dd/execution/validate.hpp) — a proposal cannot carry them,
// so it cannot override them.
#include "dd/core/json.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace dd {
namespace execution {

// ---- budgets and grants (masterplan §5.1, §6.1) ----

struct ResourceBudget {
    std::uint64_t wall_ms = 0;
    std::uint64_t max_output_bytes = 0;
    std::uint32_t max_parallel = 1;
    std::uint32_t max_retries = 0;
};

// One grant over an operation and a resource scope, not a boolean "enabled"
// flag. A child receives only a subset of its parent's grants; it cannot widen
// one (enforced where children are spawned, W7).
struct CapabilityGrant {
    std::string capability;          // "files.write", "process.spawn:<profile>", ...
    std::string resource_scope;      // what the grant covers
    std::string issuer;              // operator, local policy, parent task
    std::uint64_t expires_at_ns = 0; // 0: never expires
    std::uint64_t budget = 0;        // 0: unbounded within the task
};

struct TaskSpec {
    std::string id;
    std::string workspace;
    std::string requested_outcome;
    std::vector<std::string> constraints;
    std::vector<std::string> acceptance_criteria;
    std::vector<std::string> inputs;  // task-declared input bindings
    std::vector<CapabilityGrant> grants;
    ResourceBudget budget;
    std::string source_revision;
};

// One operation the graph runs. Deliberately carries no effect, retry,
// parallel or capability field: those are resolved from the registry when the
// graph is accepted, so a model proposal cannot author them.
struct OperationSpec {
    std::string tool;
    core::Json arguments;
    std::vector<std::string> inputs;  // task inputs or producing node ids
};

struct NodeSpec {
    std::string id;
    std::vector<std::string> depends_on;
    OperationSpec operation;
    ResourceBudget budget;
    std::vector<std::string> acceptance_checks;
    bool verification = false;
    std::string replaces;
};

struct ExecutionGraph {
    TaskSpec task;
    std::vector<NodeSpec> nodes;
    std::string revision;  // system-assigned; the journal (W5) records it
    // W17 (Phase 3): when non-empty, this graph is a revision of an existing
    // task run. The coordinator reconstructs the committed nodes from the
    // journal under this id and skips them, so a committed side effect is
    // never re-run. Empty means a fresh run.
    std::string resume_task_id;
    bool model_proposal = false;
};

// ---- states (masterplan §6.3) ----
// Status is never a free-form string: these enums plus the exhaustive
// transition predicates below are the whole vocabulary. Illegal transitions
// are rejected at runtime and pinned by tests.

enum class NodeState : std::uint8_t {
    Draft,              // proposed, not yet validated
    Ready,              // validated, dependencies satisfied or none
    Blocked,            // validated, waiting on dependencies
    Authorized,         // capability + budget check passed, intent durable
    Running,            // operation in flight
    ResultRecorded,     // result observed and durable
    Verifying,          // acceptance checks running
    Verified,           // acceptance checks passed
    Committed,          // terminal: result accepted
    Failed,             // operation or verification failed
    Cancelled,          // terminal: cancelled before, or during a safe stop
    NeedsRecovery,      // crashed, or an ambiguous external effect
    BlockedForOperator,
};

enum class TaskState : std::uint8_t {
    Proposed,
    Validated,
    Running,
    Verifying,
    Succeeded,  // terminal
    Partial,    // some nodes committed, task not complete
    Failed,     // terminal
    Cancelled,  // terminal
    BlockedForOperator,
    NeedsRecovery,
};

const char* node_state_name(NodeState);
const char* task_state_name(TaskState);

// Exhaustive transition tables. A transition outside the table is illegal:
// the caller must not apply it, and the tests pin the matrix.
bool node_transition_ok(NodeState from, NodeState to);
bool task_transition_ok(TaskState from, TaskState to);

// ---- canonical serialization and digest (masterplan §6.1, §7.1) ----
//
// canonical_json fixes a byte-stable serialization: fixed key order per
// record, set-valued lists sorted, object keys inside `arguments` sorted
// recursively. Two graphs that mean the same thing serialize identically;
// node order is insertion order and is part of the graph's identity.
std::string canonical_json(const ExecutionGraph& g);
// The graph's stable identity: SHA-256 over the canonical bytes.
std::string graph_digest(const ExecutionGraph& g);
std::string node_digest(const NodeSpec& node);

}  // namespace execution
}  // namespace dd
