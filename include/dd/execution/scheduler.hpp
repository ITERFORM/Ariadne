// W6 — the deterministic scheduler and operation executor. The scheduler
// turns a validated graph into an ordered sequence of batches and drives it
// to a terminal state, journaling every transition before the state is
// exposed. It is deliberately boring (masterplan §6.4): ready nodes are
// selected by the dependency contract, ordered by a stable key, batched only
// where the tool contracts and resource scopes allow, and run under a fixed
// concurrency cap. No work stealing, no learned policy, no adaptive tuning.
//
// Concurrency: one thread drives run(). Within a batch the operations may run
// beside each other, bounded by ScheduleOptions::max_parallel; the
// coordination is a claimed-index counter and pre-assigned result slots, so
// no lock is held and the journal stays single-writer (only the driving
// thread appends). Cancellation is an atomic flag sampled between operations:
// an operation not yet started is cancelled; one in flight is finished.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "dd/core/json.hpp"
#include "dd/execution/graph.hpp"
#include "dd/execution/journal.hpp"
#include "dd/execution/telemetry.hpp"
#include "dd/execution/validate.hpp"
#include "dd/execution/verifier.hpp"
#include "dd/tools/contract.hpp"

namespace dd {
namespace execution {

// W10: bounded resource-aware scheduling (§11). When enabled, the scheduler
// samples resources before each batch; when available memory falls below the
// floor it clamps that batch's concurrency to min_parallel. The clamp only
// ever goes DOWN — the gate can throttle a batch, never widen a cap, never
// grant a capability, never reorder a schedule. Every throttle is noted in
// the logbook and summarized in the task's terminal journal record.
struct ResourceGate {
    bool enabled = false;
    std::uint32_t min_parallel = 1;
    double mem_available_floor_mb = 512.0;
    // Injected sampler for deterministic tests; nullptr -> sample_resources().
    std::function<ResourceSnapshot()> sampler;
};

struct ScheduleOptions {
    // The concurrency cap: the largest number of operations the scheduler
    // will run beside each other. 1 means strictly serial. It bounds a batch
    // so a wide graph cannot spawn unbounded concurrent work.
    std::uint32_t max_parallel = 1;
    // Wall-clock deadline, ns since the epoch. 0 disables. An operation not
    // yet started when the deadline passes is not dispatched.
    std::uint64_t deadline_ns = 0;
    // W10: the registry generation stamped onto operation intents (§10:
    // "tool_name and registry generation"). 0 = not supplied/unknown.
    std::size_t registry_generation = 0;
    // W10: bounded resource-aware scheduling. Disabled by default; when on,
    // may only clamp max_parallel down (see ResourceGate).
    ResourceGate gate;
    // W12: optional persistent grant usage counts (parallel to
    // graph.task.grants), owned by the driving thread (e.g. Agent). When
    // supplied and sized to grants.size(), authorize_node reads and updates
    // these counts so bounded grants are enforced across batches, not reset
    // per Scheduler instance.
    std::vector<std::uint64_t>* grant_usage = nullptr;
    // W14: optional independent verifier override. When null (the default),
    // the scheduler executes node.acceptance_checks through commit_gate()
    // against graph.task.workspace and the observed tool result; no node can
    // reach Verified/Committed without passing independent evidence.
    std::function<VerifyResult(const NodeSpec&, const core::Json&, const std::string&)> verifier;
    // W16: external cancellation flags observed alongside Scheduler::cancel_
    // (e.g. Agent::interrupt_requested, delegate parent Esc, delegate job_stop).
    const std::atomic<bool>* external_cancel = nullptr;
    const std::atomic<bool>* external_cancel2 = nullptr;
    const std::atomic<bool>* external_cancel3 = nullptr;
    // W17 (Phase 1): per-node authorization gate. Consulted in authorize_node
    // before every dispatch, alongside the capability recheck. Returning a
    // non-empty string vetoes that node with the reason: the node is blocked
    // (BlockedForOperator), AuthorizationRefused is journaled, and the node
    // never reaches the executor. Empty means no gate (the batch path, which
    // already gates every call top-level, is unaffected).
    std::function<std::string(const NodeSpec&)> node_gate;
    // W17 (Phase 3): node ids already Committed in a previous round of the
    // same task (reconstructed from the journal on resume). The scheduler
    // seeds these directly to Committed instead of Ready/Blocked, so their
    // side effects are never re-run and dependents unblock immediately.
    // Empty means a fresh run (the normal path).
    std::set<std::string> pre_committed;
    std::map<std::string, core::Json> prior_results;
};

// W14: explicit separation between transport/dispatch success, tool-level
// success, and independent verification success. Valid JSON alone never
// implies tool success (handlers report errors as {"error":...}, ok:false,
// non-zero exit).
enum class DispatchStatus : std::uint8_t {
    Unspecified,  // legacy mock executor that only set `ok`
    Failed,       // transport/dispatch/exception failure before tool returned
    Ok,           // handler returned a bounded response
};

enum class ToolStatus : std::uint8_t {
    Unspecified,
    Error,        // handler reported an error envelope or non-zero exit
    Ok,           // handler completed without reporting an error
};

enum class VerificationStatus : std::uint8_t {
    NotRun,
    Failed,
    Passed,
};

// The outcome of one operation, as the executor reports it. The scheduler
// turns this into a node transition and a journal record; the executor never
// touches the journal or the node state.
struct OperationOutcome {
    bool ok = false;
    DispatchStatus dispatch = DispatchStatus::Unspecified;
    ToolStatus tool = ToolStatus::Unspecified;
    VerificationStatus verification = VerificationStatus::NotRun;
    core::Json result;  // the tool's exact result payload (preserved for model)
    std::string error;  // what went wrong, in words a model can act on
    // W10: set by the executor when it stored the (large) result in the
    // artifact store; the scheduler then journals the hash reference
    // (ArtifactHashRecorded) instead of the bytes alone.
    std::string artifact_id;
};

// Executes one operation. Injected so the scheduler is testable with a mock
// and so W7 can wire in the real tool dispatch. `op` is the node's operation
// (tool name + arguments). The scheduler owns authorization, journaling,
// result collection and ordering; the executor owns only the call. When
// max_parallel > 1 the executor may be called from several threads at once,
// so it must not share mutable state without its own synchronisation.
using OperationExecutor = std::function<OperationOutcome(const OperationSpec&)>;

// Where a node landed in the schedule. batch is 0-based dispatch order;
// position is the node's index within its batch. The scheduler collects
// results in graph order regardless of these.
struct ScheduledNode {
    std::string node_id;
    std::size_t batch = 0;
    std::size_t position = 0;
};

// The deterministic scheduler. Construct it with a graph that has already
// been through accept_graph() — the executor never receives an unvalidated
// graph — a journal to persist transitions, an executor, and options. run()
// drives the graph to a terminal state and returns it; every node transition
// is journaled before the state is exposed.
class Scheduler {
public:
    Scheduler(const ValidatedGraph& graph, Journal* journal,
              OperationExecutor executor, ScheduleOptions opt);
    ~Scheduler();
    Scheduler(const Scheduler&) = delete;
    Scheduler& operator=(const Scheduler&) = delete;

    // Runs the graph to a terminal state (Succeeded, Partial, Failed,
    // Cancelled, ...). Returns the final task state.
    TaskState run();

    // Asks the scheduler to stop. Operations not yet started are cancelled;
    // operations in flight are finished, then the task ends. Safe to call
    // from another thread while run() is in flight.
    void request_cancel();
    bool cancel_requested() const;

    // The schedule as produced: the nodes in dispatch order, each with its
    // batch and position. Valid after run().
    const std::vector<ScheduledNode>& schedule() const { return schedule_; }
    // One result per dispatched node, in graph order. Exactly one per node
    // that was dispatched; a node cancelled before it started has none.
    const std::vector<core::Json>& results() const { return results_; }
    // Each node's final state, in graph order. Valid after run().
    const std::vector<NodeState>& node_states() const { return states_; }
    // W17 (Phase 3): the task-level verification outcomes, in criterion order
    // (each {criterion, evidence, verifier, ok}). Empty when the task never
    // reached verification (cancelled / needs-recovery). Valid after run().
    const std::vector<core::Json>& task_verification() const { return task_verification_; }
    std::uint64_t terminal_seq() const { return terminal_seq_; }
    const std::string& persistence_error() const { return persistence_error_; }

private:
    // True when every node idx depends on has reached Committed.
    bool deps_committed(std::size_t idx) const;
    // Append one record to the journal (single-writer: the driving thread).
    // W13: returns false when append or required durability (Sync) failed.
    bool journal_event(const std::string& node_id, EventType type,
                       const core::Json& payload,
                       Durability durability = Durability::Buffered,
                       std::string* err = nullptr, std::uint64_t* seq = nullptr);
    // Capability + budget recheck immediately before an operation. Returns
    // false (and journals AuthorizationRefused) when the node may not run.
    bool authorize_node(std::size_t idx);
    // Run one batch: journal the intents, dispatch the operations (concurrently
    // when allowed), then fold each outcome into a state transition.
    void execute_batch(const std::vector<std::size_t>& batch);
    // The executor call for one node, from whichever thread claimed it. Writes
    // only outcomes_[idx]; never the journal or the states.
    void execute_one(std::size_t idx);
    // Fold one outcome into a node transition + journal record (main thread).
    void advance_node(std::size_t idx, const OperationOutcome& out);
    // W10: the stable operation id of node idx. Derived from the graph digest
    // so it is reproducible across runs of the same graph and joinable in the
    // journal without needing a counter (correlation key, masterplan §10).
    std::string op_id(std::size_t idx) const;

    ValidatedGraph graph_;  // copied: the scheduler outlives the caller's scope
    Journal* journal_;
    OperationExecutor executor_;
    ScheduleOptions opt_;
    std::atomic<bool> cancel_{false};

    std::vector<NodeState> states_;      // per node, graph order
    std::vector<ScheduledNode> schedule_;
    std::vector<core::Json> results_;    // per dispatched node, graph order
    // W17 (Phase 3): task-level verification outcomes (Phase 2), exposed to
    // the coordinator so the round-result payload can carry evidence refs.
    std::vector<core::Json> task_verification_;
    std::uint64_t terminal_seq_ = 0;
    std::string persistence_error_;
    std::vector<OperationOutcome> outcomes_;  // pre-sized, one slot per node
    // W12: per-grant authorization count, keyed by index into
    // graph_.graph.task.grants. Drives the grant resource-budget recheck in
    // authorize_node. Driving-thread only (authorize_node runs on the thread
    // that calls execute_batch), so no synchronisation is needed.
    std::map<std::size_t, std::uint64_t> grant_usage_;
    // W10 telemetry: wall duration per operation, graph order. Written only
    // by the thread that claimed the slot (same contract as outcomes_).
    std::vector<std::uint64_t> durations_;
    // W10 gate state (driving thread only): how many batches were throttled
    // and why. Summarized in the TaskTerminal record.
    std::uint64_t throttled_batches_ = 0;
    std::vector<std::string> throttle_reasons_;
};

}  // namespace execution
}  // namespace dd