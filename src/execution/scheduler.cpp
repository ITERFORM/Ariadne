// W6 — the deterministic scheduler. See include/dd/execution/scheduler.hpp for
// the contract. The scheduler is the only thing that drives a validated graph
// to a terminal state; the executor only makes the tool call.
#include "dd/execution/scheduler.hpp"

#include <algorithm>
#include <chrono>
#include <thread>
#include <utility>

#include "dd/core/logbook.hpp"
#include "dd/core/sha256.hpp"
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

// W13: explicit durability class by effect. Any mutating/consequential side
// effect requires a write-ahead fdatasync barrier before execution starts and
// durable persistence of its outcome/commit; pure reads stay buffered (while
// still failing closed on append errors).
Durability durability_for(tools::Effect effect) {
    switch (effect) {
        case tools::Effect::WriteFs:
        case tools::Effect::Process:
        case tools::Effect::ExternalWrite:
            return Durability::Sync;
        case tools::Effect::Read:
        case tools::Effect::Network:
        case tools::Effect::Unknown:
            return Durability::Buffered;
    }
    return Durability::Sync;
}

const char* durability_name(Durability d) {
    return d == Durability::Sync ? "sync" : "buffered";
}

const char* dispatch_status_name(DispatchStatus s) {
    switch (s) {
        case DispatchStatus::Ok: return "ok";
        case DispatchStatus::Failed: return "failed";
        case DispatchStatus::Unspecified: return "unspecified";
    }
    return "unspecified";
}

const char* tool_status_name(ToolStatus s) {
    switch (s) {
        case ToolStatus::Ok: return "ok";
        case ToolStatus::Error: return "error";
        case ToolStatus::Unspecified: return "unspecified";
    }
    return "unspecified";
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
    return cancel_.load(std::memory_order_acquire) ||
           (opt_.external_cancel &&
            opt_.external_cancel->load(std::memory_order_acquire)) ||
           (opt_.external_cancel2 &&
            opt_.external_cancel2->load(std::memory_order_acquire)) ||
           (opt_.external_cancel3 &&
            opt_.external_cancel3->load(std::memory_order_acquire));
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

bool Scheduler::journal_event(const std::string& node_id, EventType type,
                              const core::Json& payload, Durability durability,
                              std::string* err, std::uint64_t* seq) {
    if (!journal_) return true;
    JournalEvent ev;
    ev.task_id = graph_.graph.task.id;
    ev.node_id = node_id;
    ev.timestamp_ns = now_ns();
    ev.type = type;
    ev.graph_revision = graph_.graph.revision;
    ev.payload = payload;
    const AppendResult res = journal_->append_with(ev, durability);
    const bool ok = res.appended && (durability != Durability::Sync || res.durable);
    if (!ok) {
        const std::string why =
            res.error.empty() ? "journal persistence failed" : res.error;
        core::logbook::emit(core::logbook::Level::Error, "execution", "journal.persist_failed",
                            {{"task", core::logbook::S(graph_.graph.task.id)},
                             {"node", core::logbook::S(node_id)},
                             {"event", core::logbook::S(event_type_name(type))},
                             {"durability", core::logbook::S(durability_name(durability))},
                             {"appended", core::logbook::B(res.appended)},
                             {"durable", core::logbook::B(res.durable)},
                             {"why", core::logbook::S(why)}});
        if (err) *err = why;
        if (persistence_error_.empty()) persistence_error_ = why;
    }
    if (ok && seq) *seq = res.seq;
    return ok;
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

    // W17 (Phase 1): per-node authorization gate. Consulted before every
    // dispatch, alongside the capability recheck below. A veto blocks the
    // node (BlockedForOperator is the legal transition from Ready/Blocked —
    // the same state a capability refusal lands in), journals
    // AuthorizationRefused, and the node never reaches the executor. The
    // gate is the ToolGate the top-level path consults per tool call, now
    // applied per graph node as well (Phase 1 §4.1 step 3).
    if (opt_.node_gate) {
        const std::string veto = opt_.node_gate(graph_.graph.nodes[idx]);
        if (!veto.empty()) {
            core::Json why = core::json_obj();
            core::obj_set(why, "reason", core::json_str("node gate veto"));
            core::obj_set(why, "detail", core::json_str(veto));
            journal_event(nid, EventType::AuthorizationRefused, why);
            if (node_transition_ok(states_[idx], NodeState::BlockedForOperator)) {
                states_[idx] = NodeState::BlockedForOperator;
            }
            core::Json err = core::json_obj();
            core::obj_set(err, "error", core::json_str("authorization refused: " + veto));
            results_[idx] = err;
            return false;
        }
    }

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
    std::string jerr;
    if (!journal_event(nid, EventType::NodeAuthorized, ok, Durability::Buffered, &jerr)) {
        if (node_transition_ok(states_[idx], NodeState::BlockedForOperator)) {
            states_[idx] = NodeState::BlockedForOperator;
        }
        core::Json err = core::json_obj();
        core::obj_set(err, "error",
                      core::json_str("execution aborted: journal authorization record failed: " +
                                     jerr));
        results_[idx] = err;
        return false;
    }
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
        out.dispatch = DispatchStatus::Failed;
        out.tool = ToolStatus::Error;
        out.error = e.what();
    } catch (...) {
        out.ok = false;
        out.dispatch = DispatchStatus::Failed;
        out.tool = ToolStatus::Error;
        out.error = "executor threw an unknown exception";
    }
    // W14: normalize explicit dispatch/tool stages and defense-in-depth check
    // against JSON error envelopes so valid JSON can never masquerade as success.
    if (out.dispatch == DispatchStatus::Unspecified) {
        out.dispatch = out.ok ? DispatchStatus::Ok : DispatchStatus::Failed;
    }
    if (out.tool == ToolStatus::Unspecified) {
        out.tool = (out.ok && out.dispatch == DispatchStatus::Ok) ? ToolStatus::Ok
                                                                  : ToolStatus::Error;
    }
    std::string payload_err;
    if (out.tool == ToolStatus::Ok && tool_result_has_error(out.result, &payload_err)) {
        out.tool = ToolStatus::Error;
        if (out.error.empty()) out.error = payload_err;
    }
    out.ok = (out.dispatch == DispatchStatus::Ok && out.tool == ToolStatus::Ok);
    // W10 telemetry: wall duration of the executor call. This thread owns
    // this slot (the same claim contract as outcomes_), so the write is safe.
    durations_[idx] = mono_ns() - t0;
    outcomes_[idx] = std::move(out);
}

void Scheduler::advance_node(std::size_t idx, const OperationOutcome& out) {
    const std::string& nid = graph_.graph.nodes[idx].id;
    const Durability dur = durability_for(graph_.nodes[idx].contract.effect);

    auto mark_needs_recovery = [&](const std::string& stage, const std::string& why) {
        if (node_transition_ok(states_[idx], NodeState::NeedsRecovery)) {
            states_[idx] = NodeState::NeedsRecovery;
        }
        core::Json err = core::json_obj();
        core::obj_set(err, "error",
                      core::json_str("needs_recovery: journal persistence failed at " + stage +
                                     ": " + why));
        results_[idx] = err;
    };

    // W10/W13/W14: persist OperationResult with explicit dispatch_status and
    // tool_status before exposing ResultRecorded.
    const std::string oid = op_id(idx);
    const bool tool_ok =
        out.ok && out.dispatch == DispatchStatus::Ok && out.tool == ToolStatus::Ok;
    core::Json result_ev = core::json_obj();
    core::obj_set(result_ev, "ok", core::json_bool(tool_ok));
    core::obj_set(result_ev, "dispatch_status",
                  core::json_str(dispatch_status_name(out.dispatch)));
    core::obj_set(result_ev, "tool_status",
                  core::json_str(tool_status_name(out.tool)));
    core::obj_set(result_ev, "operation_id", core::json_str(oid));
    core::obj_set(result_ev, "result_category",
                  core::json_str(tool_ok ? "ok"
                                         : (out.dispatch == DispatchStatus::Ok ? "tool_error"
                                                                               : "dispatch_error")));
    core::obj_set(result_ev, "duration_ns",
                  core::json_num(static_cast<double>(durations_[idx])));
    const std::size_t result_bytes = core::json_dump(out.result).size();
    core::obj_set(result_ev, "result_bytes",
                  core::json_num(static_cast<double>(result_bytes)));
    if (!out.error.empty()) {
        core::obj_set(result_ev, "error", core::json_str(out.error));
    }
    if (graph_.graph.model_proposal) {
        core::Json summary = core::json_obj();
        core::obj_set(summary, "ok", core::json_bool(tool_ok));
        if (!out.error.empty()) core::obj_set(summary, "error", core::json_str(out.error));
        if (!out.artifact_id.empty())
            core::obj_set(summary, "artifact_id", core::json_str(out.artifact_id));
        core::obj_set(result_ev, "result", summary);
    }
    std::string jerr;
    if (!journal_event(nid, EventType::OperationResult, result_ev, dur, &jerr)) {
        mark_needs_recovery("operation_result", jerr);
        return;
    }

    // Running -> ResultRecorded: the result is observed and persisted.
    if (node_transition_ok(states_[idx], NodeState::ResultRecorded)) {
        states_[idx] = NodeState::ResultRecorded;
    }

    // Record artifact reference whenever produced (even on tool errors).
    if (!out.artifact_id.empty()) {
        core::Json art = core::json_obj();
        core::obj_set(art, "artifact_id", core::json_str(out.artifact_id));
        core::obj_set(art, "operation_id", core::json_str(oid));
        core::obj_set(art, "result_bytes",
                      core::json_num(static_cast<double>(result_bytes)));
        if (!journal_event(nid, EventType::ArtifactHashRecorded, art, Durability::Buffered,
                           &jerr)) {
            mark_needs_recovery("artifact_hash_recorded", jerr);
            return;
        }
    }

    if (tool_ok) {
        // W14: ResultRecorded -> Verifying -> (Verified -> Committed | Failed).
        // Independent verification runs EVERY acceptance check via commit_gate()
        // (or the configured verifier). SUCCEEDED/Committed is impossible
        // without real passing evidence.
        if (node_transition_ok(states_[idx], NodeState::Verifying)) {
            states_[idx] = NodeState::Verifying;
        }
        const auto& node = graph_.graph.nodes[idx];
        const std::string verification_id = oid + ":v";
        const std::string verifier_name = opt_.verifier ? "custom" : "commit_gate";
        core::Json vs = core::json_obj();
        core::obj_set(vs, "verification_id", core::json_str(verification_id));
        core::Json checks = core::json_arr();
        for (const auto& check : node.acceptance_checks) {
            core::arr_push(checks, core::json_str(check));
        }
        core::obj_set(vs, "checks", checks);
        core::obj_set(vs, "verifier", core::json_str(verifier_name));
        if (!journal_event(nid, EventType::VerificationStarted, vs, Durability::Buffered, &jerr)) {
            mark_needs_recovery("verification_started", jerr);
            return;
        }

        // Determine whether this node is terminal (no other node depends on it).
        bool has_dependents = false;
        for (const auto& other : graph_.graph.nodes) {
            if (std::find(other.depends_on.begin(), other.depends_on.end(), nid) !=
                other.depends_on.end()) {
                has_dependents = true;
                break;
            }
        }

        VerifyResult vr;
        std::vector<std::string> ev_lines;
        if (opt_.verifier) {
            vr = opt_.verifier(node, out.result, graph_.graph.task.workspace);
            if (!vr.evidence.empty()) ev_lines.push_back(vr.evidence);
        } else if (node.acceptance_checks.empty()) {
            if (!has_dependents) {
                vr.ok = false;
                vr.reason = "terminal node has no acceptance checks";
                vr.evidence = vr.reason;
                ev_lines.push_back(vr.evidence);
            } else {
                vr = result_verifier("ok", &out.result);
                ev_lines.push_back(vr.evidence);
            }
        } else {
            vr.ok = commit_gate(node.acceptance_checks, ev_lines, graph_.graph.task.workspace,
                                &out.result, ExecutionProfile::Full, graph_.graph.model_proposal);
            if (!vr.ok) {
                vr.reason = ev_lines.empty() ? "acceptance check failed" : ev_lines.back();
            }
            for (const auto& line : ev_lines) {
                if (!vr.evidence.empty()) vr.evidence += "; ";
                vr.evidence += line;
            }
        }

        outcomes_[idx].verification =
            vr.ok ? VerificationStatus::Passed : VerificationStatus::Failed;

        if (!vr.ok) {
            core::Json cf = core::json_obj();
            core::obj_set(cf, "verification_id", core::json_str(verification_id));
            core::obj_set(cf, "verifier", core::json_str(verifier_name));
            core::obj_set(cf, "reason", core::json_str(vr.reason));
            core::Json ev_arr = core::json_arr();
            for (const auto& line : ev_lines) core::arr_push(ev_arr, core::json_str(line));
            core::obj_set(cf, "evidence", ev_arr);
            if (!journal_event(nid, EventType::CheckFailed, cf, dur, &jerr)) {
                mark_needs_recovery("check_failed", jerr);
                return;
            }
            if (node_transition_ok(states_[idx], NodeState::Failed)) {
                states_[idx] = NodeState::Failed;
            }
            core::Json fail = core::json_obj();
            core::obj_set(fail, "error", core::json_str("verification failed: " + vr.reason));
            core::obj_set(fail, "operation_id", core::json_str(oid));
            core::obj_set(fail, "verification_id", core::json_str(verification_id));
            if (graph_.graph.model_proposal && out.dispatch == DispatchStatus::Failed &&
            graph_.nodes[idx].contract.mutates()) {
            core::obj_set(fail, "effect_uncertain", core::json_bool(true));
            states_[idx] = NodeState::NeedsRecovery;
        }
        journal_event(nid, EventType::NodeFailed, fail, dur);
            core::Json err = core::json_obj();
            core::obj_set(err, "error", core::json_str("verification failed: " + vr.reason));
            if (out.result.type == core::Json::Obj) {
                core::obj_set(err, "tool_result", out.result);
            }
            results_[idx] = err;
            return;
        }

        if (node_transition_ok(states_[idx], NodeState::Verified)) {
            states_[idx] = NodeState::Verified;
        }
        core::Json cp = core::json_obj();
        core::obj_set(cp, "verification_id", core::json_str(verification_id));
        core::obj_set(cp, "verifier", core::json_str(verifier_name));
        core::Json ev_arr = core::json_arr();
        for (const auto& line : ev_lines) core::arr_push(ev_arr, core::json_str(line));
        core::obj_set(cp, "evidence", ev_arr);
        if (!journal_event(nid, EventType::CheckPassed, cp, Durability::Buffered, &jerr)) {
            mark_needs_recovery("check_passed", jerr);
            return;
        }
        core::Json committed = core::json_obj();
        core::obj_set(committed, "operation_id", core::json_str(oid));
        core::obj_set(committed, "verification_id", core::json_str(verification_id));
        // W13: commit record must be durable before exposing Committed state.
        if (!journal_event(nid, EventType::NodeCommitted, committed, Durability::Sync, &jerr)) {
            mark_needs_recovery("node_committed", jerr);
            return;
        }
        if (node_transition_ok(states_[idx], NodeState::Committed)) {
            states_[idx] = NodeState::Committed;
        }
        results_[idx] = out.result;
    } else {
        // ResultRecorded -> Failed. Preserve the tool's exact JSON payload in
        // results_[idx] (so the model still receives stdout/stderr/hints/error
        // verbatim), while recording NodeFailed — never Committed.
        if (node_transition_ok(states_[idx], NodeState::Failed)) {
            states_[idx] = NodeState::Failed;
        }
        core::Json fail = core::json_obj();
        core::obj_set(fail, "error", core::json_str(out.error));
        core::obj_set(fail, "operation_id", core::json_str(oid));
        core::obj_set(fail, "dispatch_status",
                      core::json_str(dispatch_status_name(out.dispatch)));
        core::obj_set(fail, "tool_status",
                      core::json_str(tool_status_name(out.tool)));
        if (graph_.graph.model_proposal && out.dispatch == DispatchStatus::Failed &&
            graph_.nodes[idx].contract.mutates()) {
            core::obj_set(fail, "effect_uncertain", core::json_bool(true));
            states_[idx] = NodeState::NeedsRecovery;
        }
        journal_event(nid, EventType::NodeFailed, fail, dur);
        if (out.result.type == core::Json::Obj) {
            results_[idx] = out.result;
        } else {
            core::Json err = core::json_obj();
            core::obj_set(err, "error", core::json_str(out.error));
            results_[idx] = err;
        }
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

    // W13: write-ahead durability barrier before any external side effect.
    // Every consequential operation requires Durability::Sync (write +
    // fdatasync). If intent persistence fails, the node FAILS CLOSED before
    // execution and is never dispatched.
    std::vector<std::size_t> dispatchable;
    dispatchable.reserve(authorized.size());
    for (std::size_t idx : authorized) {
        const auto& node = graph_.graph.nodes[idx];
        const auto& resolved = graph_.nodes[idx];   // contract + scope: resolved at accept
        const Durability dur = durability_for(resolved.contract.effect);
        core::Json intent = core::json_obj();
        core::obj_set(intent, "tool", core::json_str(node.operation.tool));
        core::obj_set(intent, "operation_id", core::json_str(op_id(idx)));
        core::obj_set(intent, "effect", core::json_str(
                          tools::ToolContract::effect_name(resolved.contract.effect)));
        core::obj_set(intent, "retry", core::json_str(
                          tools::ToolContract::retry_name(resolved.contract.retry)));
        core::obj_set(intent, "parallel", core::json_str(
                          tools::ToolContract::parallel_name(resolved.contract.parallel)));
        core::obj_set(intent, "durability", core::json_str(durability_name(dur)));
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
        std::string jerr;
        if (!journal_event(node.id, EventType::OperationIntent, intent, dur, &jerr)) {
            if (node_transition_ok(states_[idx], NodeState::BlockedForOperator)) {
                states_[idx] = NodeState::BlockedForOperator;
            }
            core::Json err = core::json_obj();
            core::obj_set(err, "error",
                          core::json_str("execution aborted before side effect: durable "
                                         "operation_intent failed: " +
                                         jerr));
            results_[idx] = err;
            continue;
        }
        dispatchable.push_back(idx);
    }
    if (dispatchable.empty()) return;

    // Authorized -> Running.
    for (std::size_t idx : dispatchable) {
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
    const std::size_t n = dispatchable.size();
    std::vector<char> executed(n, 0);
    if (cap <= 1 || n == 1) {
        for (std::size_t s = 0; s < n; ++s) {
            const std::size_t idx = dispatchable[s];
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
            threads.emplace_back([this, &next, &dispatchable, &executed, n] {
                std::size_t i;
                while ((i = next.fetch_add(1, std::memory_order_relaxed)) < n) {
                    if (cancel_requested()) break;
                    execute_one(dispatchable[i]);
                    executed[i] = 1;  // this worker exclusively owns slot i
                }
            });
        }
        for (auto& th : threads) th.join();
    }

    // Fold each *executed* outcome into a state transition + journal record
    // (main thread). Slots a cancel left un-run keep their Authorized/Running
    // state for the terminal cancel pass.
    for (std::size_t s = 0; s < n; ++s) {
        const std::size_t idx = dispatchable[s];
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
        // W17 (Phase 3): a node already Committed in a previous round of the
        // same task (resume) is seeded straight to Committed — its side effect
        // is never re-run and dependents unblock immediately.
        if (opt_.pre_committed.count(graph_.graph.nodes[i].id)) {
            states_[i] = NodeState::Committed;
            if (const auto it = opt_.prior_results.find(graph_.graph.nodes[i].id);
                it != opt_.prior_results.end())
                results_[i] = it->second;
        } else {
            states_[i] = graph_.graph.nodes[i].depends_on.empty() ? NodeState::Ready
                                                                  : NodeState::Blocked;
        }
    }

    TaskState task = TaskState::Validated;
    std::string init_err;
    bool init_ok = journal_event("", EventType::TaskCreated, core::json_obj(),
                                 Durability::Buffered, &init_err);
    // W10: the validation record carries the task's durable context (§10):
    // workspace, source revision, registry generation and the grants this
    // run is allowed to exercise.
    if (init_ok) {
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
        if (graph_.graph.model_proposal) {
            core::obj_set(gv, "requested_outcome", core::json_str(graph_.graph.task.requested_outcome));
            core::Json criteria = core::json_arr();
            for (const auto& criterion : graph_.graph.task.acceptance_criteria)
                core::arr_push(criteria, core::json_str(criterion));
            core::obj_set(gv, "criteria", criteria);
            core::Json definitions = core::json_obj();
            for (const auto& node : graph_.graph.nodes) {
                core::Json definition = core::json_obj();
                core::obj_set(definition, "digest", core::json_str(node_digest(node)));
                core::obj_set(definition, "ready", core::json_bool(node.depends_on.empty()));
                core::obj_set(definition, "verification", core::json_bool(node.verification));
                if (!node.replaces.empty())
                    core::obj_set(definition, "replaces", core::json_str(node.replaces));
                core::obj_set(definitions, node.id, definition);
            }
            core::obj_set(gv, "node_definitions", definitions);
        }
        init_ok = journal_event("", EventType::GraphValidated, gv, Durability::Buffered, &init_err);
    }
    if (!init_ok) {
        // W13: persistence failed before any node started; fail closed.
        for (std::size_t i = 0; i < n; ++i) {
            if (node_transition_ok(states_[i], NodeState::BlockedForOperator)) {
                states_[i] = NodeState::BlockedForOperator;
            }
            core::Json err = core::json_obj();
            core::obj_set(err, "error",
                          core::json_str("execution aborted: journal init failed: " + init_err));
            results_[i] = err;
        }
        if (task_transition_ok(task, TaskState::BlockedForOperator))
            task = TaskState::BlockedForOperator;
        return task;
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
    std::size_t needs_recovery = 0;
    std::size_t blocked = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (states_[i] == NodeState::Committed) ++committed;
        else if (states_[i] == NodeState::NeedsRecovery) ++needs_recovery;
        else if (states_[i] == NodeState::BlockedForOperator) ++blocked;
    }

    // W17 Phase 2 — task-level verification. Once every node is terminal the
    // task enters Verifying and the independent verifier evaluates the
    // shell-free acceptance criteria over the journaled node commitment; a node
    // executor never decides task success. Succeeded requires every criterion
    // to pass, so a failing criterion downgrades the task instead of being
    // ignored. Cancelled / NeedsRecovery tasks skip verification: they never
    // reached a verifiable terminal state.
    bool all_criteria_passed = true;
    if (needs_recovery == 0 && !cancel_requested()) {
        if (task_transition_ok(task, TaskState::Verifying)) task = TaskState::Verifying;

        std::vector<std::pair<std::string, bool>> node_commitment;
        node_commitment.reserve(n);
        const auto replay = journal_ && graph_.graph.model_proposal ? reconstruct(journal_->dir())
                                                                   : Reconstruction{};
        const auto recorded = replay.tasks.find(graph_.graph.task.id);
        for (std::size_t i = 0; i < n; ++i) {
            const auto& id = graph_.graph.nodes[i].id;
            bool committed = states_[i] == NodeState::Committed;
            if (journal_ && graph_.graph.model_proposal) {
                if (!replay.clean || recorded == replay.tasks.end()) {
                    all_criteria_passed = false;
                    committed = false;
                } else {
                    const auto entry = recorded->second.nodes.find(id);
                    committed = entry != recorded->second.nodes.end() &&
                                entry->second.state == NodeState::Committed;
                    if (committed != (states_[i] == NodeState::Committed)) all_criteria_passed = false;
                }
            }
            node_commitment.emplace_back(id, committed);
        }

        const std::string verification_id = graph_.digest + ":task-v";
        core::Json vs = core::json_obj();
        core::obj_set(vs, "verification_id", core::json_str(verification_id));
        core::Json checks = core::json_arr();
        for (const auto& criterion : graph_.graph.task.acceptance_criteria) {
            core::arr_push(checks, core::json_str(criterion));
        }
        core::obj_set(vs, "checks", checks);
        core::obj_set(vs, "verifier", core::json_str("task_criteria"));
        std::string jerr;
        if (!journal_event("", EventType::VerificationStarted, vs, Durability::Buffered, &jerr)) {
            // Fail closed: verification could not be recorded, so the task may
            // not claim Succeeded even if every node committed.
            all_criteria_passed = false;
        }

        const auto verdicts =
            verify_task_criteria(graph_.graph.task.acceptance_criteria, node_commitment,
                                 graph_.graph.task.workspace);
        for (std::size_t i = 0; i < verdicts.size(); ++i) {
            const auto& v = verdicts[i];
            core::Json payload = core::json_obj();
            core::obj_set(payload, "verification_id", core::json_str(verification_id));
            core::obj_set(payload, "criterion",
                          core::json_str(graph_.graph.task.acceptance_criteria[i]));
            core::obj_set(payload, "evidence", core::json_str(v.evidence));
            core::obj_set(payload, "verifier", core::json_str("task_criteria"));
            // W17 (Phase 3): keep the outcome for the round-result payload.
            core::Json outcome = core::json_obj();
            core::obj_set(outcome, "criterion",
                          core::json_str(graph_.graph.task.acceptance_criteria[i]));
            core::obj_set(outcome, "evidence", core::json_str(v.evidence));
            core::obj_set(outcome, "verifier", core::json_str("task_criteria"));
            core::obj_set(outcome, "ok", core::json_bool(v.ok));
            const EventType type = v.ok ? EventType::CheckPassed : EventType::CheckFailed;
            std::uint64_t seq = 0;
            const bool recorded = journal_event("", type, payload, Durability::Buffered, nullptr, &seq);
            if (seq) core::obj_set(outcome, "journal_seq", core::json_str(std::to_string(seq)));
            task_verification_.push_back(std::move(outcome));
            if (!v.ok || !recorded) all_criteria_passed = false;
        }
    }

    TaskState final_state;
    if (needs_recovery > 0 || (!persistence_error_.empty() && committed > 0)) {
        final_state = TaskState::NeedsRecovery;
    } else if (cancel_requested()) {
        final_state = TaskState::Cancelled;
    } else if (committed == n && all_criteria_passed) {
        final_state = TaskState::Succeeded;
    } else if (committed == 0 && blocked > 0) {
        final_state = TaskState::BlockedForOperator;
    } else if (committed == 0) {
        final_state = TaskState::Failed;
    } else {
        final_state = TaskState::Partial;
    }
    // Walk the task state machine to the terminal state legally. Verifying was
    // already entered above when verification ran; a skipped verification
    // (cancel / needs-recovery) leaves the task Running, and Running permits
    // those terminal states directly.
    if (task_transition_ok(task, final_state)) task = final_state;

    core::Json terminal = core::json_obj();
    core::obj_set(terminal, "committed", core::json_num(static_cast<double>(committed)));
    core::obj_set(terminal, "total", core::json_num(static_cast<double>(n)));
    core::obj_set(terminal, "state", core::json_str(task_state_name(final_state)));
    core::obj_set(terminal, "concurrency_cap",
                  core::json_num(static_cast<double>(opt_.max_parallel)));
    core::obj_set(terminal, "throttled_batches",
                  core::json_num(static_cast<double>(throttled_batches_)));
    core::Json reasons = core::json_arr();
    for (const auto& reason : throttle_reasons_) {
        core::arr_push(reasons, core::json_str(reason));
    }
    core::obj_set(terminal, "throttle_reasons", reasons);
    core::obj_set(terminal, "graph_digest", core::json_str(graph_.digest));
    if (graph_.graph.model_proposal) {
        core::Json shape = core::json_arr();
        core::Json tools = core::json_arr();
        std::map<std::string, std::size_t> positions;
        for (std::size_t i = 0; i < n; ++i) positions.emplace(graph_.graph.nodes[i].id, i);
        for (const auto& node : graph_.graph.nodes) {
            core::Json step = core::json_obj();
            core::obj_set(step, "tool", core::json_str(node.operation.tool));
            core::obj_set(step, "verification", core::json_bool(node.verification));
            std::vector<std::size_t> dependencies;
            for (const auto& dependency : node.depends_on) dependencies.push_back(positions.at(dependency));
            std::sort(dependencies.begin(), dependencies.end());
            core::Json edges = core::json_arr();
            for (const auto index : dependencies) core::arr_push(edges, core::json_num(index));
            core::obj_set(step, "dependencies", edges);
            core::arr_push(shape, step);
            core::arr_push(tools, core::json_str(node.operation.tool));
        }
        core::obj_set(terminal, "task_shape", core::json_str(core::sha256_hex(core::json_dump(shape))));
        core::obj_set(terminal, "tools", tools);
    }
    if (!journal_event("", EventType::TaskTerminal, terminal, Durability::Sync, nullptr,
                       &terminal_seq_)) {
        return task == TaskState::BlockedForOperator ? task : TaskState::NeedsRecovery;
    }

    return task;
}

}  // namespace execution
}  // namespace dd