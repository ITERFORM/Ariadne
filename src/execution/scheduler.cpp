// W6 — the deterministic scheduler. See include/dd/execution/scheduler.hpp for
// the contract. The scheduler is the only thing that drives a validated graph
// to a terminal state; the executor only makes the tool call.
#include "dd/execution/scheduler.hpp"

#include <algorithm>
#include <chrono>
#include <thread>
#include <utility>

#include "dd/core/logbook.hpp"
#include "dd/execution/graph.hpp"
#include "dd/execution/telemetry.hpp"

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
    durations_.assign(n, 0);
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

std::string Scheduler::op_id(std::size_t idx) const {
    const std::string& nid = graph_.graph.nodes[idx].id;
    const std::string& dg = graph_.digest;
    if (dg.size() >= 16) return nid + "@" + dg.substr(0, 16);
    return nid + "@" + std::to_string(idx);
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
        core::Json err = core::json_obj();
        core::obj_set(err, "error", core::json_str("authorization refused: deadline passed"));
        results_[idx] = err;
        return false;
    }

    // W12: capability + issuer + scope + expiry + budget recheck immediately
    // before the operation. accept_graph() checked the whole graph at
    // validation time; this is the "immediately before each operation" re-check
    // (§6.4). When opt_.grant_usage is supplied, counts persist across batches.
    const auto& grants = graph_.graph.task.grants;
    const auto& scope = graph_.nodes[idx].scope;
    const bool ext_usage = opt_.grant_usage && opt_.grant_usage->size() == grants.size();
    auto current_used = [&](std::size_t gi) -> std::uint64_t {
        if (ext_usage) return (*opt_.grant_usage)[gi];
        auto it = grant_usage_.find(gi);
        return it != grant_usage_.end() ? it->second : 0;
    };

    std::map<std::size_t, std::uint64_t> pending;
    for (const auto& cap : graph_.nodes[idx].required_capabilities) {
        bool any_authorized = false;
        std::size_t chosen = static_cast<std::size_t>(-1);
        for (std::size_t gi = 0; gi < grants.size(); ++gi) {
            if (!grant_authorizes(grants[gi], cap, scope, now, graph_.graph.task.workspace))
                continue;
            any_authorized = true;
            if (grants[gi].budget > 0) {
                const std::uint64_t used = current_used(gi) + pending[gi];
                if (used >= grants[gi].budget) continue;  // exhausted: try the next
            }
            chosen = gi;
            break;
        }
        if (chosen == static_cast<std::size_t>(-1)) {
            const std::string reason =
                any_authorized ? "grant budget exhausted" : "capability not granted";
            core::Json why = core::json_obj();
            core::obj_set(why, "reason", core::json_str(reason));
            core::obj_set(why, "capability", core::json_str(cap));
            journal_event(nid, EventType::AuthorizationRefused, why);
            if (node_transition_ok(states_[idx], NodeState::BlockedForOperator)) {
                states_[idx] = NodeState::BlockedForOperator;
            }
            core::Json err = core::json_obj();
            core::obj_set(err, "error",
                          core::json_str("authorization refused: " + reason + " (" + cap + ")"));
            results_[idx] = err;
            return false;
        }
        if (grants[chosen].budget > 0) pending[chosen]++;
    }

    // Commit the budget usage of the bounded grants this operation consumed.
    for (const auto& [gi, count] : pending) {
        if (ext_usage) (*opt_.grant_usage)[gi] += count;
        else grant_usage_[gi] += count;
    }

    core::Json ok = core::json_obj();
    core::obj_set(ok, "granted", core::json_bool(true));
    // W10: which capabilities this decision covered (§10 capability_decision).
    core::Json caps = core::json_arr();
    for (const auto& cap : graph_.nodes[idx].required_capabilities) {
        core::arr_push(caps, core::json_str(cap));
    }
    core::obj_set(ok, "capabilities", caps);
    journal_event(nid, EventType::NodeAuthorized, ok);
    return true;
}

void Scheduler::execute_one(std::size_t idx) {
    const OperationSpec& op = graph_.graph.nodes[idx].operation;
    const std::uint64_t t0 = mono_ns();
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
    // W10 telemetry: wall duration of the executor call. This thread owns
    // this slot (the same claim contract as outcomes_), so the write is safe.
    durations_[idx] = mono_ns() - t0;
    outcomes_[idx] = std::move(out);
}

void Scheduler::advance_node(std::size_t idx, const OperationOutcome& out) {
    const std::string& nid = graph_.graph.nodes[idx].id;

    // Running -> ResultRecorded: the result is observed and durable.
    if (node_transition_ok(states_[idx], NodeState::ResultRecorded)) {
        states_[idx] = NodeState::ResultRecorded;
    }

    // W10: the result record carries the correlation id and the measured
    // telemetry (§10: "operation_id, category, duration, result bytes").
    const std::string oid = op_id(idx);
    core::Json result_ev = core::json_obj();
    core::obj_set(result_ev, "ok", core::json_bool(out.ok));
    core::obj_set(result_ev, "operation_id", core::json_str(oid));
    core::obj_set(result_ev, "result_category",
                  core::json_str(out.ok ? "ok" : "error"));
    core::obj_set(result_ev, "duration_ns",
                  core::json_num(static_cast<double>(durations_[idx])));
    const std::size_t result_bytes = core::json_dump(out.result).size();
    core::obj_set(result_ev, "result_bytes",
                  core::json_num(static_cast<double>(result_bytes)));
    if (!out.error.empty()) {
        core::obj_set(result_ev, "error", core::json_str(out.error));
    }
    journal_event(nid, EventType::OperationResult, result_ev);

    if (out.ok) {
        // W10: when the executor stored a large result, the journal carries
        // the content-addressed reference alongside the byte count.
        if (!out.artifact_id.empty()) {
            core::Json art = core::json_obj();
            core::obj_set(art, "artifact_id", core::json_str(out.artifact_id));
            core::obj_set(art, "operation_id", core::json_str(oid));
            core::obj_set(art, "result_bytes",
                          core::json_num(static_cast<double>(result_bytes)));
            journal_event(nid, EventType::ArtifactHashRecorded, art);
        }

        // ResultRecorded -> Verifying -> Verified -> Committed. W6 does the
        // state walk with a trivial verifier; W8 supplies the real acceptance
        // checks. The node reaches a terminal state either way.
        if (node_transition_ok(states_[idx], NodeState::Verifying)) {
            states_[idx] = NodeState::Verifying;
        }
        // W10: the verification walk is journaled under a stable verification
        // id, so a report can answer "what proved this result?" (§10). The
        // basis names the trivial verifier this walk runs until W8's real
        // acceptance checks are wired into the walk.
        const std::string verification_id = oid + ":v";
        core::Json vs = core::json_obj();
        core::obj_set(vs, "verification_id", core::json_str(verification_id));
        core::Json checks = core::json_arr();
        for (const auto& check : graph_.graph.nodes[idx].acceptance_checks) {
            core::arr_push(checks, core::json_str(check));
        }
        core::obj_set(vs, "checks", checks);
        core::obj_set(vs, "verifier", core::json_str("w6-trivial"));
        journal_event(nid, EventType::VerificationStarted, vs);
        if (node_transition_ok(states_[idx], NodeState::Verified)) {
            states_[idx] = NodeState::Verified;
        }
        core::Json cp = core::json_obj();
        core::obj_set(cp, "verification_id", core::json_str(verification_id));
        core::obj_set(cp, "basis", core::json_str("w6-trivial-verifier"));
        journal_event(nid, EventType::CheckPassed, cp);
        if (node_transition_ok(states_[idx], NodeState::Committed)) {
            states_[idx] = NodeState::Committed;
        }
        core::Json committed = core::json_obj();
        core::obj_set(committed, "operation_id", core::json_str(oid));
        core::obj_set(committed, "verification_id", core::json_str(verification_id));
        journal_event(nid, EventType::NodeCommitted, committed);
        results_[idx] = out.result;
    } else {
        // ResultRecorded -> Failed.
        if (node_transition_ok(states_[idx], NodeState::Failed)) {
            states_[idx] = NodeState::Failed;
        }
        core::Json fail = core::json_obj();
        core::obj_set(fail, "error", core::json_str(out.error));
        core::obj_set(fail, "operation_id", core::json_str(oid));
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
    // this record). W10: the intent carries the full correlation payload
    // (§10) — operation id, contract classes, resource scope, workspace,
    // source revision and registry generation — so a report can answer "why
    // did Ariadne run this command, what authorized it, what did it touch?"
    // without consulting the graph again.
    for (std::size_t idx : authorized) {
        const auto& node = graph_.graph.nodes[idx];
        const auto& resolved = graph_.nodes[idx];   // contract + scope: resolved at accept
        core::Json intent = core::json_obj();
        core::obj_set(intent, "tool", core::json_str(node.operation.tool));
        core::obj_set(intent, "operation_id", core::json_str(op_id(idx)));
        core::obj_set(intent, "effect", core::json_str(
                          tools::ToolContract::effect_name(resolved.contract.effect)));
        core::obj_set(intent, "retry", core::json_str(
                          tools::ToolContract::retry_name(resolved.contract.retry)));
        core::obj_set(intent, "parallel", core::json_str(
                          tools::ToolContract::parallel_name(resolved.contract.parallel)));
        core::Json scope_paths = core::json_arr();
        for (const auto& path : resolved.scope.paths) {
            core::arr_push(scope_paths, core::json_str(path));
        }
        core::obj_set(intent, "scope_paths", scope_paths);
        core::obj_set(intent, "program", core::json_str(resolved.scope.program));
        core::obj_set(intent, "endpoint", core::json_str(resolved.scope.endpoint));
        core::obj_set(intent, "workspace", core::json_str(graph_.graph.task.workspace));
        core::obj_set(intent, "source_revision",
                      core::json_str(graph_.graph.task.source_revision));
        core::obj_set(intent, "registry_generation",
                      core::json_num(static_cast<double>(opt_.registry_generation)));
        journal_event(node.id, EventType::OperationIntent, intent);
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

    // W10: bounded resource-aware scheduling (§11). The gate samples before
    // dispatch and may only clamp concurrency DOWN; it never widens the cap,
    // never grants anything, never reorders. The throttle is noted in the
    // logbook and summarized in the TaskTerminal record.
    std::uint32_t cap = opt_.max_parallel;
    if (opt_.gate.enabled) {
        const ResourceSnapshot snap =
            opt_.gate.sampler ? opt_.gate.sampler() : sample_resources();
        if (snap.ok && snap.mem_available_mb < opt_.gate.mem_available_floor_mb) {
            cap = std::min<std::uint32_t>(
                cap, std::max<std::uint32_t>(opt_.gate.min_parallel, 1));
            ++throttled_batches_;
            const std::string reason =
                "mem_available_mb " + std::to_string(snap.mem_available_mb) +
                " < floor " + std::to_string(opt_.gate.mem_available_floor_mb) +
                " -> cap " + std::to_string(cap);
            if (throttle_reasons_.size() < 16) throttle_reasons_.push_back(reason);
            core::logbook::emit(core::logbook::Level::Warn, "execution", "resource.throttle",
                                {{"task", core::logbook::S(graph_.graph.task.id)},
                                 {"mem_available_mb", core::logbook::N(snap.mem_available_mb)},
                                 {"floor_mb", core::logbook::N(opt_.gate.mem_available_floor_mb)},
                                 {"effective_cap", core::logbook::N(static_cast<double>(cap))},
                                 {"reason", core::logbook::S(reason)}});
        }
    }

    // Dispatch. Serial when capped at 1 or a single node; otherwise a bounded
    // set of worker threads claims batch slots through one atomic counter and
    // writes only its pre-assigned outcome slot — no lock, no shared mutable
    // state beyond the counter.
    const std::size_t n = authorized.size();
    std::vector<char> executed(n, 0);
    if (cap <= 1 || n == 1) {
        for (std::size_t s = 0; s < n; ++s) {
            const std::size_t idx = authorized[s];
            if (cancel_requested()) break;  // not yet started: leave for cancel
            execute_one(idx);
            executed[s] = 1;
        }
    } else {
        std::atomic<std::size_t> next{0};
        const unsigned nthreads =
            static_cast<unsigned>(std::min<std::size_t>(n, cap));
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
    // W10: the validation record carries the task's durable context (§10):
    // workspace, source revision, registry generation and the grants this
    // run is allowed to exercise.
    {
        core::Json gv = core::json_obj();
        core::obj_set(gv, "workspace", core::json_str(graph_.graph.task.workspace));
        core::obj_set(gv, "source_revision",
                      core::json_str(graph_.graph.task.source_revision));
        core::obj_set(gv, "registry_generation",
                      core::json_num(static_cast<double>(opt_.registry_generation)));
        core::obj_set(gv, "nodes", core::json_num(static_cast<double>(n)));
        core::Json grants = core::json_arr();
        for (const auto& grant : graph_.graph.task.grants) {
            core::Json g = core::json_obj();
            core::obj_set(g, "capability", core::json_str(grant.capability));
            core::obj_set(g, "scope", core::json_str(grant.resource_scope));
            core::obj_set(g, "issuer", core::json_str(grant.issuer));
            core::obj_set(g, "expires_at_ns",
                          core::json_num(static_cast<double>(grant.expires_at_ns)));
            core::arr_push(grants, g);
        }
        core::obj_set(gv, "grants", grants);
        journal_event("", EventType::GraphValidated, gv);
    }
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
    // W10: the terminal state's name. The W5 reconstruction fold advances the
    // task state only when the terminal record names it (journal.cpp
    // apply_event) -- without this, the reconstruction of a real fabric
    // journal stops at "validated" and the trace report cannot say the task
    // finished.
    core::obj_set(terminal, "state", core::json_str(task_state_name(final_state)));
    // W10: the terminal record summarizes the run's resource throttling (§11).
    core::obj_set(terminal, "concurrency_cap",
                  core::json_num(static_cast<double>(opt_.max_parallel)));
    core::obj_set(terminal, "throttled_batches",
                  core::json_num(static_cast<double>(throttled_batches_)));
    core::Json reasons = core::json_arr();
    for (const auto& reason : throttle_reasons_) {
        core::arr_push(reasons, core::json_str(reason));
    }
    core::obj_set(terminal, "throttle_reasons", reasons);
    journal_event("", EventType::TaskTerminal, terminal);

    return task;
}

}  // namespace execution
}  // namespace dd