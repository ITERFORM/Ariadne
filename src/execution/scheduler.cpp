// W6 — the deterministic scheduler. See include/dd/execution/scheduler.hpp for
// the contract. The scheduler is the only thing that drives a validated graph
// to a terminal state; the executor only makes the tool call.
#include "dd/execution/scheduler.hpp"

#include <algorithm>
#include <chrono>
#include <thread>
#include <utility>

#include "dd/execution/graph.hpp"

namespace dd {
namespace execution {

namespace {

std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

// Index of a node by id, or -1. The graph is small; a linear scan keeps the
// scheduler free of a side table that would have to be kept in sync.
int find_node_index(const ExecutionGraph& g, const std::string& id) {
    for (std::size_t i = 0; i < g.nodes.size(); ++i) {
        if (g.nodes[i].id == id) return static_cast<int>(i);
    }
    return -1;
}

bool is_terminal(NodeState s) {
    return s == NodeState::Committed || s == NodeState::Cancelled;
}

}  // anon

Scheduler::Scheduler(const ValidatedGraph& graph, Journal* journal,
                     OperationExecutor executor, ScheduleOptions opt)
    : graph_(graph), journal_(journal), executor_(std::move(executor)), opt_(opt) {
    const std::size_t n = graph_.graph.nodes.size();
    states_.assign(n, NodeState::Draft);
    results_.resize(n);
    outcomes_.resize(n);
}

Scheduler::~Scheduler() = default;

bool Scheduler::cancel_requested() const {
    return cancel_.load(std::memory_order_acquire);
}

void Scheduler::request_cancel() {
    cancel_.store(true, std::memory_order_release);
}

bool Scheduler::deps_committed(std::size_t idx) const {
    for (const auto& dep_id : graph_.graph.nodes[idx].depends_on) {
        const int j = find_node_index(graph_.graph, dep_id);
        if (j < 0) return false;  // unknown dependency: never ready
        if (states_[static_cast<std::size_t>(j)] != NodeState::Committed) return false;
    }
    return true;
}

void Scheduler::journal_event(const std::string& node_id, EventType type,
                              const core::Json& payload) {
    if (!journal_) return;
    JournalEvent ev;
    ev.task_id = graph_.graph.task.id;
    ev.node_id = node_id;
    ev.timestamp_ns = now_ns();
    ev.type = type;
    ev.graph_revision = graph_.graph.revision;
    ev.payload = payload;
    journal_->append(ev);
}

bool Scheduler::authorize_node(std::size_t idx) {
    const std::string& nid = graph_.graph.nodes[idx].id;
    const std::uint64_t now = now_ns();

    // Budget recheck: a deadline that has passed stops dispatch.
    if (opt_.deadline_ns > 0 && now > opt_.deadline_ns) {
        core::Json why = core::json_obj();
        core::obj_set(why, "reason", core::json_str("deadline passed"));
        journal_event(nid, EventType::AuthorizationRefused, why);
        if (node_transition_ok(states_[idx], NodeState::BlockedForOperator)) {
            states_[idx] = NodeState::BlockedForOperator;
        }
        return false;
    }

    // Capability recheck: every required capability must still be covered by
    // a non-expired grant. accept_graph() checked this at validation time; this
    // is the "immediately before each operation" re-check (§6.4).
    for (const auto& cap : graph_.nodes[idx].required_capabilities) {
        bool covered = false;
        for (const auto& grant : graph_.graph.task.grants) {
            if (grant.capability == cap &&
                (grant.expires_at_ns == 0 || now < grant.expires_at_ns)) {
                covered = true;
                break;
            }
        }
        if (!covered) {
            core::Json why = core::json_obj();
            core::obj_set(why, "reason", core::json_str("capability not granted"));
            core::obj_set(why, "capability", core::json_str(cap));
            journal_event(nid, EventType::AuthorizationRefused, why);
            if (node_transition_ok(states_[idx], NodeState::BlockedForOperator)) {
                states_[idx] = NodeState::BlockedForOperator;
            }
            return false;
        }
    }

    core::Json ok = core::json_obj();
    core::obj_set(ok, "granted", core::json_bool(true));
    journal_event(nid, EventType::NodeAuthorized, ok);
    return true;
}

void Scheduler::execute_one(std::size_t idx) {
    const OperationSpec& op = graph_.graph.nodes[idx].operation;
    OperationOutcome out;
    try {
        out = executor_(op);
    } catch (const std::exception& e) {
        out.ok = false;
        out.error = e.what();
    } catch (...) {
        out.ok = false;
        out.error = "executor threw an unknown exception";
    }
    outcomes_[idx] = std::move(out);
}

void Scheduler::advance_node(std::size_t idx, const OperationOutcome& out) {
    const std::string& nid = graph_.graph.nodes[idx].id;

    // Running -> ResultRecorded: the result is observed and durable.
    if (node_transition_ok(states_[idx], NodeState::ResultRecorded)) {
        states_[idx] = NodeState::ResultRecorded;
    }

    core::Json result_ev = core::json_obj();
    core::obj_set(result_ev, "ok", core::json_bool(out.ok));
    journal_event(nid, EventType::OperationResult, result_ev);

    if (out.ok) {
        // ResultRecorded -> Verifying -> Verified -> Committed. W6 does the
        // state walk with a trivial verifier; W8 supplies the real acceptance
        // checks. The node reaches a terminal state either way.
        if (node_transition_ok(states_[idx], NodeState::Verifying)) {
            states_[idx] = NodeState::Verifying;
        }
        if (node_transition_ok(states_[idx], NodeState::Verified)) {
            states_[idx] = NodeState::Verified;
        }
        if (node_transition_ok(states_[idx], NodeState::Committed)) {
            states_[idx] = NodeState::Committed;
        }
        journal_event(nid, EventType::NodeCommitted, core::json_obj());
        results_[idx] = out.result;
    } else {
        // ResultRecorded -> Failed.
        if (node_transition_ok(states_[idx], NodeState::Failed)) {
            states_[idx] = NodeState::Failed;
        }
        core::Json fail = core::json_obj();
        core::obj_set(fail, "error", core::json_str(out.error));
        journal_event(nid, EventType::NodeFailed, fail);
        core::Json err = core::json_obj();
        core::obj_set(err, "error", core::json_str(out.error));
        results_[idx] = err;
    }
}

void Scheduler::execute_batch(const std::vector<std::size_t>& batch) {
    // A cancel that landed before this batch was reached leaves every node in
    // it un-touched (Ready/Blocked); the terminal cancel pass in run() owns
    // them. Nothing here may move them toward Running.
    if (cancel_requested()) return;

    // Capability + budget recheck immediately before each operation (§6.4).
    std::vector<std::size_t> authorized;
    authorized.reserve(batch.size());
    for (std::size_t idx : batch) {
        if (authorize_node(idx)) authorized.push_back(idx);
    }
    if (authorized.empty()) return;

    // Journal the durable intent before any external side effect, so a crash
    // mid-operation is recoverable rather than blindly repeated (W7/W8 read
    // this record).
    for (std::size_t idx : authorized) {
        core::Json intent = core::json_obj();
        core::obj_set(intent, "tool",
                      core::json_str(graph_.graph.nodes[idx].operation.tool));
        journal_event(graph_.graph.nodes[idx].id, EventType::OperationIntent, intent);
    }

    // Authorized -> Running.
    for (std::size_t idx : authorized) {
        if (node_transition_ok(states_[idx], NodeState::Authorized)) {
            states_[idx] = NodeState::Authorized;
        }
        if (node_transition_ok(states_[idx], NodeState::Running)) {
            states_[idx] = NodeState::Running;
        }
    }

    // Dispatch. Serial when capped at 1 or a single node; otherwise a bounded
    // set of worker threads claims batch slots through one atomic counter and
    // writes only its pre-assigned outcome slot — no lock, no shared mutable
    // state beyond the counter.
    const std::size_t n = authorized.size();
    std::vector<char> executed(n, 0);
    if (opt_.max_parallel <= 1 || n == 1) {
        for (std::size_t s = 0; s < n; ++s) {
            const std::size_t idx = authorized[s];
            if (cancel_requested()) break;  // not yet started: leave for cancel
            execute_one(idx);
            executed[s] = 1;
        }
    } else {
        std::atomic<std::size_t> next{0};
        const unsigned nthreads =
            static_cast<unsigned>(std::min<std::size_t>(n, opt_.max_parallel));
        std::vector<std::thread> threads;
        threads.reserve(nthreads);
        for (unsigned t = 0; t < nthreads; ++t) {
            threads.emplace_back([this, &next, &authorized, n] {
                std::size_t i;
                while ((i = next.fetch_add(1, std::memory_order_relaxed)) < n) {
                    execute_one(authorized[i]);
                }
            });
        }
        for (auto& th : threads) th.join();
        // Every slot in a parallel batch is claimed before join returns.
        std::fill(executed.begin(), executed.end(), 1);
    }

    // Fold each *executed* outcome into a state transition + journal record
    // (main thread). Slots a cancel left un-run keep their Authorized/Running
    // state for the terminal cancel pass.
    for (std::size_t s = 0; s < n; ++s) {
        const std::size_t idx = authorized[s];
        if (executed[s] && states_[idx] == NodeState::Running) {
            advance_node(idx, outcomes_[idx]);
        }
    }
}

TaskState Scheduler::run() {
    const std::size_t n = graph_.graph.nodes.size();

    // Seed the node states from the dependency contract: a node with no
    // dependencies is Ready, one waiting on dependencies is Blocked.
    for (std::size_t i = 0; i < n; ++i) {
        states_[i] = graph_.graph.nodes[i].depends_on.empty() ? NodeState::Ready
                                                              : NodeState::Blocked;
    }

    TaskState task = TaskState::Validated;
    journal_event("", EventType::TaskCreated, core::json_obj());
    journal_event("", EventType::GraphValidated, core::json_obj());
    if (task_transition_ok(task, TaskState::Running)) task = TaskState::Running;

    // The deterministic loop (§6.4). Each pass re-derives the ready set, so a
    // node only becomes runnable once everything it depends on is Committed.
    while (!cancel_requested()) {
        std::vector<std::size_t> ready;
        for (std::size_t i = 0; i < n; ++i) {
            if ((states_[i] == NodeState::Ready || states_[i] == NodeState::Blocked) &&
                deps_committed(i)) {
                ready.push_back(i);
            }
        }
        if (ready.empty()) break;

        // Stable ordering: node id ascending. Same graph, same order, every
        // run — this is what makes the schedule reproducible.
        std::sort(ready.begin(), ready.end(), [&](std::size_t a, std::size_t b) {
            return graph_.graph.nodes[a].id < graph_.graph.nodes[b].id;
        });

        // Conflict-aware batching: an Exclusive node runs alone; nodes whose
        // resource scopes collide are split apart; a batch never exceeds the
        // concurrency cap.
        std::vector<std::vector<std::size_t>> batches;
        std::vector<std::size_t> current;
        for (std::size_t idx : ready) {
            const bool exclusive =
                graph_.nodes[idx].contract.parallel == tools::Parallel::Exclusive;
            bool conflict = false;
            for (std::size_t other : current) {
                if (tools::scopes_conflict(graph_.nodes[idx].scope,
                                           graph_.nodes[other].scope)) {
                    conflict = true;
                    break;
                }
            }
            const bool full = current.size() >= opt_.max_parallel;
            if (!current.empty() && (exclusive || conflict || full)) {
                batches.push_back(current);
                current.clear();
            }
            current.push_back(idx);
        }
        if (!current.empty()) batches.push_back(current);

        // Record the schedule and run each batch. The batch index and the
        // node's position within it are fixed here, so the schedule is a
        // faithful record of the dispatch grouping.
        for (std::size_t k = 0; k < batches.size(); ++k) {
            const auto& batch = batches[k];
            for (std::size_t p = 0; p < batch.size(); ++p) {
                ScheduledNode sn;
                sn.node_id = graph_.graph.nodes[batch[p]].id;
                sn.batch = k;
                sn.position = p;
                schedule_.push_back(sn);
            }
            execute_batch(batch);
        }
    }

    // Cancellation: anything not yet started is cancelled; anything in flight
    // was already finished by the loop above.
    if (cancel_requested()) {
        for (std::size_t i = 0; i < n; ++i) {
            if (!is_terminal(states_[i]) &&
                (states_[i] == NodeState::Ready || states_[i] == NodeState::Blocked ||
                 states_[i] == NodeState::Authorized || states_[i] == NodeState::Running)) {
                if (node_transition_ok(states_[i], NodeState::Cancelled)) {
                    states_[i] = NodeState::Cancelled;
                    journal_event(graph_.graph.nodes[i].id, EventType::NodeCancelled,
                                  core::json_obj());
                }
            }
        }
    }

    // Fold the node outcomes into the task's terminal state.
    std::size_t committed = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (states_[i] == NodeState::Committed) ++committed;
    }
    TaskState final_state;
    if (cancel_requested()) {
        final_state = TaskState::Cancelled;
    } else if (committed == n) {
        final_state = TaskState::Succeeded;
    } else if (committed == 0) {
        final_state = TaskState::Failed;
    } else {
        final_state = TaskState::Partial;
    }
    // Walk the task state machine to the terminal state legally.
    if (task_transition_ok(task, TaskState::Verifying)) task = TaskState::Verifying;
    if (task_transition_ok(task, final_state)) task = final_state;

    core::Json terminal = core::json_obj();
    core::obj_set(terminal, "committed", core::json_num(static_cast<double>(committed)));
    core::obj_set(terminal, "total", core::json_num(static_cast<double>(n)));
    journal_event("", EventType::TaskTerminal, terminal);

    return task;
}

}  // namespace execution
}  // namespace dd