// W7 — the execution coordinator. Adapt a tool-call batch into a validated
// graph, run it through the Scheduler, and map the results back to the call
// order. When the fabric is disabled, a tool is unclassified, or the batch
// cannot be validated, the coordinator declines and the legacy path runs.
#include "dd/execution/coordinator.hpp"

#include "dd/core/json.hpp"
#include "dd/core/logbook.hpp"
#include "dd/execution/artifact.hpp"
#include "dd/execution/journal.hpp"
#include "dd/execution/sandbox.hpp"
#include "dd/execution/scheduler.hpp"
#include "dd/execution/validate.hpp"
#include "dd/execution/verifier.hpp"
#include "dd/tools/contract.hpp"
#include "dd/tools/registry.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <set>

#include <unistd.h>

namespace dd {
namespace execution {

namespace {

std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

bool proposal_task_id(const std::string& id) {
    return id.starts_with("proposal-") && id.size() > 42 && id.size() <= 62 &&
           id[41] == '-' && id.find_first_not_of("0123456789abcdef", 9) == 41 &&
           id.find_first_not_of("0123456789", 42) == std::string::npos;
}

std::string error_json(const std::string& msg) {
    core::Json o = core::json_obj();
    core::obj_set(o, "error", core::json_str(msg));
    return core::json_dump(o);
}

// W15: determine the effective OS isolation profile for a process operation.
// Returns the strictest profile required by either CoordinatorOptions or the
// authorizing grant ("process.spawn:sandboxed" > "process.spawn:restricted" >
// bare "process.spawn"). If ANY grant requires Sandboxed/Restricted and no
// bare/unrestricted grant covers it, that stricter profile is enforced.
ExecutionProfile required_process_profile(const std::vector<CapabilityGrant>& grants,
                                          ExecutionProfile configured_floor) {
    ExecutionProfile eff = configured_floor;
    bool saw_full = false;
    bool saw_restricted = false;
    bool saw_sandboxed = false;
    for (const auto& gr : grants) {
        if (gr.capability == "process.spawn" || gr.capability == "process.spawn:full")
            saw_full = true;
        else if (gr.capability == "process.spawn:restricted")
            saw_restricted = true;
        else if (gr.capability == "process.spawn:sandboxed")
            saw_sandboxed = true;
    }
    if (!saw_full) {
        if (saw_sandboxed && eff != ExecutionProfile::Sandboxed)
            eff = ExecutionProfile::Sandboxed;
        else if (saw_restricted && eff == ExecutionProfile::Full)
            eff = ExecutionProfile::Restricted;
    }
    return eff;
}

std::string sandbox_result_json(const std::string& cmd, const SandboxResult& sr) {
    core::Json o = core::json_obj();
    core::obj_set(o, "cmd", core::json_str(cmd));
    core::obj_set(o, "profile", core::json_str(execution_profile_name(sr.profile)));
    core::obj_set(o, "sandboxed", core::json_bool(sr.sandboxed));
    core::Json enf = core::json_obj();
    core::obj_set(enf, "rlimits", core::json_bool(sr.enforced.rlimits_applied));
    core::obj_set(enf, "no_new_privs", core::json_bool(sr.enforced.no_new_privs));
    core::obj_set(enf, "user_ns", core::json_bool(sr.enforced.user_ns));
    core::obj_set(enf, "net_ns", core::json_bool(sr.enforced.net_ns));
    core::obj_set(enf, "mount_ns", core::json_bool(sr.enforced.mount_ns));
    core::obj_set(enf, "landlock", core::json_bool(sr.enforced.landlock));
    core::obj_set(enf, "seccomp", core::json_bool(sr.enforced.seccomp));
    core::obj_set(enf, "env_sanitized", core::json_bool(sr.enforced.env_sanitized));
    core::obj_set(o, "enforced", enf);
    if (sr.refused || !sr.spawned || sr.timed_out || sr.cancelled) {
        core::obj_set(o, "error",
                      core::json_str(sr.error.empty() ? "sandbox execution failed" : sr.error));
        if (!sr.output.empty()) core::obj_set(o, "stdout", core::json_str(sr.output));
        return core::json_dump(o);
    }
    core::obj_set(o, "exit", core::json_num(static_cast<double>(sr.exit_code)));
    core::obj_set(o, "stdout", core::json_str(sr.output));
    if (sr.output_truncated) core::obj_set(o, "truncated", core::json_bool(true));
    if (!sr.error.empty()) core::obj_set(o, "error", core::json_str(sr.error));
    return core::json_dump(o);
}

}  // anon

ExecutionCoordinator::ExecutionCoordinator(tools::ToolRegistry* registry, CoordinatorOptions opt)
    : registry_(registry), opt_(std::move(opt)) {}

std::optional<ExecutionGraph> ExecutionCoordinator::build_graph(
    const std::vector<core::ToolCall>& calls, std::string& decline_reason) {
    ExecutionGraph g;

    // W13: collision-resistant task identity (128-bit CSPRNG + monotonic seq),
    // safe across PID reuse and concurrent agents sharing a journal root.
    g.task.id = make_task_id("fabric");
    g.task.workspace = opt_.workspace;
    g.task.source_revision = opt_.source_revision;
    g.task.requested_outcome = "execute tool batch";
    // W17 Phase 2: task criteria are machine-checkable and shell-free. The
    // fabric batch succeeds exactly when every dispatched call committed.
    g.task.acceptance_criteria = {"task:all_committed"};
    g.task.budget.wall_ms = 60000;
    g.task.budget.max_output_bytes = 64 * 1024 * 1024;
    g.task.budget.max_parallel = opt_.max_parallel;
    g.task.budget.max_retries = 0;

    // Every tool must carry a classified contract before it may enter
    // supervised execution.
    for (const auto& call : calls) {
        const auto contract = registry_->contract_of(call.name);
        if (!contract.supervised_ok()) {
            decline_reason = "tool '" + call.name + "' has no classified contract";
            return std::nullopt;
        }
    }

    // W12: the coordinator is NOT an issuer. It consumes the trusted grants
    // the agent handed over (fabric_grants) verbatim and never mints its own.
    g.task.grants = opt_.grants;

    // Create nodes in call order. Two calls whose scopes conflict (including
    // exclusive tools or writes to overlapping paths) are chained with a
    // dependency edge in call order so valid sequential batches serialize
    // deterministically while disjoint calls stay parallel.
    std::vector<tools::ToolContract> contracts;
    std::vector<tools::ResourceScope> scopes;
    contracts.reserve(calls.size());
    scopes.reserve(calls.size());

    for (std::size_t i = 0; i < calls.size(); ++i) {
        NodeSpec node;
        node.id = "n" + std::to_string(i);
        node.operation.tool = calls[i].name;
        bool repaired = false;
        node.operation.arguments = core::json_parse_args(calls[i].arguments, repaired);
        if (repaired || node.operation.arguments.type != core::Json::Obj) {
            decline_reason = repaired
                                 ? "tool '" + calls[i].name + "' arguments were truncated"
                                 : "tool '" + calls[i].name + "' arguments are not a JSON object";
            return std::nullopt;
        }
        const tools::ToolContract c = registry_->contract_of(calls[i].name);
        const tools::ResourceScope sc = tools::resolve_scope(
            c, calls[i].name, registry_->get_toolset_for_tool(calls[i].name),
            node.operation.arguments);

        // W14: attach executable acceptance checks, never prose placeholders.
        // Every call must satisfy result:ok (no tool error envelope or non-zero
        // exit); built-in filesystem writes additionally require independent
        // post-write file existence verification.
        node.acceptance_checks = {"result:ok"};
        if ((calls[i].name == "write_file" || calls[i].name == "edit_file") &&
            !sc.paths.empty()) {
            for (const auto& p : sc.paths) {
                node.acceptance_checks.push_back("invariant:file_exists:" + p);
            }
        }
        for (std::size_t j = 0; j < i; ++j) {
            if ((c.mutates() || contracts[j].mutates()) &&
                tools::scopes_conflict(sc, scopes[j])) {
                node.depends_on.push_back("n" + std::to_string(j));
            }
        }
        contracts.push_back(c);
        scopes.push_back(sc);
        g.nodes.push_back(std::move(node));
    }

    return g;
}

CoordinationResult ExecutionCoordinator::run(const std::vector<core::ToolCall>& calls) {
    CoordinationResult result;

    if (!opt_.enabled) {
        result.decline_reason = "fabric disabled";
        return result;
    }

    if (!registry_) {
        result.decline_reason = "no registry";
        return result;
    }

    if (calls.empty()) {
        result.decline_reason = "empty batch";
        return result;
    }

    // W12: resolve ToolGate decisions up front so no supervised operation can
    // bypass tripwires or policy. When Agent::execute_tool_calls() already ran
    // the gate once into pre_vetoed, consume those decisions verbatim so
    // once-only tripwires never fire twice even if an unclassified tool
    // declines into the legacy path.
    std::vector<core::ToolCall> fabric_calls;
    std::vector<std::size_t> allowed_idx;  // fabric_calls[i] == calls[allowed_idx[i]]
    std::vector<std::string> veto_text(calls.size());
    bool any_vetoed = false;

    const bool has_pre_vetoed = opt_.pre_vetoed.size() == calls.size();
    if (has_pre_vetoed) {
        for (std::size_t i = 0; i < calls.size(); ++i) {
            if (opt_.pre_vetoed[i]) {
                any_vetoed = true;
                veto_text[i] = *opt_.pre_vetoed[i];
            } else {
                fabric_calls.push_back(calls[i]);
                allowed_idx.push_back(i);
            }
        }
    } else if (opt_.veto_fn) {
        // Standalone caller: only consult veto_fn if the batch is not a pure
        // unclassified-tool decline.
        bool all_unclassified = true;
        for (const auto& call : calls) {
            if (registry_->contract_of(call.name).supervised_ok()) {
                all_unclassified = false;
                break;
            }
        }
        if (all_unclassified) {
            result.decline_reason =
                "tool '" + calls[0].name + "' has no classified contract";
            return result;
        }
        for (std::size_t i = 0; i < calls.size(); ++i) {
            if (auto v = opt_.veto_fn(calls[i])) {
                any_vetoed = true;
                veto_text[i] = *v;
            } else {
                fabric_calls.push_back(calls[i]);
                allowed_idx.push_back(i);
            }
        }
    } else {
        fabric_calls = calls;
        allowed_idx.resize(calls.size());
        for (std::size_t i = 0; i < calls.size(); ++i) allowed_idx[i] = i;
    }

    result.results.resize(calls.size());
    for (std::size_t i = 0; i < calls.size(); ++i)
        if (any_vetoed && !veto_text[i].empty()) result.results[i] = veto_text[i];

    if (any_vetoed && fabric_calls.empty()) {
        // Every call vetoed: the gate decided the whole batch, so it is
        // handled and the legacy path must not re-run it.
        result.handled = true;
        return result;
    }

    // Separate classified vs unclassified remaining calls. Unclassified tools
    // (e.g. MCP) are the ONLY reason an enabled fabric declines to the legacy
    // path — and even then, we MUST first verify that any classified sibling
    // calls in the same batch are authorized so an unclassified tool cannot
    // smuggle an unauthorized write into legacy execution.
    std::vector<core::ToolCall> classified_calls;
    std::string first_unclassified;
    for (const auto& call : fabric_calls) {
        if (registry_->contract_of(call.name).supervised_ok()) {
            classified_calls.push_back(call);
        } else if (first_unclassified.empty()) {
            first_unclassified = call.name;
        }
    }

    auto fail_closed = [&](const std::string& reason,
                           const std::vector<Violation>* violations = nullptr) {
        core::logbook::emit(core::logbook::Level::Warn, "execution", "fabric.refused",
                            {{"reason", core::logbook::S(reason)}});
        result.handled = true;
        result.refused = true;
        result.decline_reason = reason;
        for (std::size_t i = 0; i < allowed_idx.size(); ++i) {
            std::string node_msg = reason;
            if (violations && !violations->empty() && !(*violations)[0].node_id.empty()) {
                const std::string nid = "n" + std::to_string(i);
                for (const auto& v : *violations) {
                    if (v.node_id == nid) {
                        node_msg = v.code + ": " + v.message;
                        break;
                    }
                }
            }
            result.results[allowed_idx[i]] = error_json("execution refused: " + node_msg);
        }
        return result;
    };

    if (!first_unclassified.empty()) {
        if (!classified_calls.empty()) {
            std::string sub_err;
            auto sub_graph = build_graph(classified_calls, sub_err);
            if (!sub_graph) return fail_closed(sub_err);
            Acceptance sub_acc =
                accept_graph(*sub_graph, *registry_, now_ns(), opt_.grant_usage);
            if (!sub_acc.ok) {
                return fail_closed("validation failed: " + sub_acc.violations[0].code + ": " +
                                       sub_acc.violations[0].message,
                                   &sub_acc.violations);
            }
        }
        result.results.clear();
        result.decline_reason =
            "tool '" + first_unclassified + "' has no classified contract";
        return result;
    }

    // Build the graph for the classified, non-vetoed calls.
    std::string build_err;
    auto graph = build_graph(fabric_calls, build_err);
    if (!graph) {
        return fail_closed(build_err);
    }

    // Validate the graph against trusted grants, scopes, expiry, and budgets.
    // Failure FAILS CLOSED: never downgrade an unauthorized batch to legacy.
    Acceptance acc = accept_graph(*graph, *registry_, now_ns(), opt_.grant_usage);
    if (!acc.ok) {
        return fail_closed("validation failed: " + acc.violations[0].code + ": " +
                               acc.violations[0].message,
                           &acc.violations);
    }

    ValidatedGraph vg = *acc.graph;

    // W10: the accepted graph carries the revision the journal records; when
    // the graph arrived without one, the acceptance digest is the revision.
    if (vg.graph.revision.empty()) vg.graph.revision = vg.digest;

    // W10/W12: open the durable trace. Persistence failure FAILS CLOSED:
    // never execute unpersisted and never fall back to the legacy path.
    std::unique_ptr<Journal> journal;
    {
        std::string err;
        journal = open_journal(vg.graph.task.id, err);
        if (!opt_.journal_dir.empty() && !journal) {
            return fail_closed("execution journal could not be opened: " + err);
        }
    }
    Journal* journal_ptr = journal.get();

    // The artifact store is enrichment, not a gate: when it cannot be opened,
    // results still flow through the journal with their byte counts.
    std::unique_ptr<ArtifactStore> store;
    if (!opt_.artifact_dir.empty()) {
        std::string err;
        store = ArtifactStore::open(opt_.artifact_dir, &err);
        if (!store) {
            core::logbook::emit(core::logbook::Level::Warn, "execution", "artifact.open_failed",
                                {{"why", core::logbook::S(err)}});
        }
    }

    // Run the Scheduler.
    ScheduleOptions opt;
    opt.max_parallel = opt_.max_parallel;
    // W10: stamp the registry generation onto every operation intent (§10).
    opt.registry_generation = registry_->generation();
    opt.gate = opt_.gate;
    opt.grant_usage = opt_.grant_usage;
    opt.external_cancel = opt_.external_cancel;
    opt.external_cancel2 = opt_.external_cancel2;
    opt.external_cancel3 = opt_.external_cancel3;
    // The batch path gates every call top-level (pre_vetoed / veto_fn above),
    // so it does not consult the per-node gate; only the proposal path does.

    OperationExecutor exec = make_run_executor(vg, journal_ptr, store.get());

    Scheduler sched(vg, journal_ptr, exec, opt);
    sched.run();

    // W12/W16: map the fabric results back to the call order. Cancelled nodes
    // receive the exact legacy cancellation envelope so tape semantics match.
    const auto& sched_results = sched.results();
    const auto& sched_states = sched.node_states();
    for (std::size_t i = 0; i < fabric_calls.size(); ++i) {
        const std::size_t call_idx = allowed_idx[i];
        if (i < sched_states.size() && sched_states[i] == NodeState::Cancelled) {
            result.results[call_idx] = "[Tool execution cancelled — " + fabric_calls[i].name +
                                       " was skipped due to user interrupt]";
        } else if (i < sched_results.size() && sched_results[i].type == core::Json::Obj) {
            // Check if there's a __raw__ field.
            if (const auto* raw = core::json_get(sched_results[i], "__raw__"); raw && raw->type == core::Json::Str) {
                result.results[call_idx] = raw->str;
            } else {
                result.results[call_idx] = core::json_dump(sched_results[i]);
            }
        } else {
            // The node did not produce a result.
            result.results[call_idx] = "{\"error\":\"node did not complete\"}";
        }
    }

    result.handled = true;
    return result;
}

// ---- W17 (Phase 1): shared run machinery + the proposal path ----

std::unique_ptr<Journal> ExecutionCoordinator::open_journal(const std::string& task_id,
                                                            std::string& err) const {
    if (opt_.journal_dir.empty()) return nullptr;  // unpersisted mode
    const std::filesystem::path jdir = std::filesystem::path(opt_.journal_dir) / task_id;
    return Journal::open(jdir, {}, &err);
}

OperationExecutor ExecutionCoordinator::make_run_executor(ValidatedGraph& vg, Journal* journal_ptr,
                                                          ArtifactStore* store) const {
    const ExecutionProfile proc_profile =
        required_process_profile(vg.graph.task.grants, opt_.process_profile);
    return [this, store, &vg, journal_ptr,
            proc_profile](const OperationSpec& op) -> OperationOutcome {
        OperationOutcome out;
        std::string raw;

        // W15: when a run_terminal call requires Restricted/Sandboxed OS
        // isolation (via CoordinatorOptions or a profiled process.spawn:*
        // grant), execute it through the unified run_sandboxed() launcher so
        // real kernel policies are enforced and unavailable isolation fails
        // closed.
        const bool isolate_terminal =
            (op.tool == "run_terminal" && proc_profile != ExecutionProfile::Full);
        if (isolate_terminal) {
            std::string cmd;
            if (op.arguments.type == core::Json::Obj) {
                if (const core::Json* c = core::json_get(op.arguments, "command");
                    c && c->type == core::Json::Str)
                    cmd = c->str;
                else if (const core::Json* c2 = core::json_get(op.arguments, "cmd");
                         c2 && c2->type == core::Json::Str)
                    cmd = c2->str;
            }
            SandboxOptions sopt = opt_.sandbox_options;
            sopt.task_id = vg.graph.task.id;
            sopt.graph_revision = vg.graph.revision;
            if (!sopt.cancel) sopt.cancel = opt_.external_cancel;
            if (!sopt.cancel2) sopt.cancel2 = opt_.external_cancel2;
            if (!sopt.cancel3) sopt.cancel3 = opt_.external_cancel3;
            const SandboxResult sr =
                run_sandboxed(vg.graph.task.workspace, cmd, proc_profile, sopt, journal_ptr);
            raw = sandbox_result_json(cmd, sr);
        } else {
            raw = registry_->dispatch(op.tool, op.arguments);
        }
        // W14: distinguish transport/dispatch success from tool-level success.
        // ToolRegistry::dispatch() returns valid JSON for handler errors too
        // (e.g. {"error":"permission denied"}, ok:false, non-zero exit), so
        // valid JSON never implies tool success.
        bool parsed = true;
        try {
            out.result = core::json_parse_strict(raw);
            out.dispatch = DispatchStatus::Ok;
            std::string tool_err;
            if (tool_result_has_error(out.result, &tool_err)) {
                out.tool = ToolStatus::Error;
                out.ok = false;
                out.error = tool_err;
            } else {
                out.tool = ToolStatus::Ok;
                out.ok = true;
            }
        } catch (...) {
            // The result is not valid JSON. Wrap raw output; empty response
            // fails dispatch, non-empty raw output succeeds dispatch.
            parsed = false;
            out.result = core::json_obj();
            core::obj_set(out.result, "__raw__", core::json_str(raw));
            out.dispatch = DispatchStatus::Ok;
            out.tool = ToolStatus::Ok;
            out.ok = true;
        }
        // W10: large results live in the artifact store; the journal carries
        // the content-addressed reference (ArtifactHashRecorded).
        if (store && raw.size() > opt_.artifact_threshold_bytes) {
            ArtifactMeta meta;
            meta.media_type = parsed ? "application/json" : "text/plain";
            meta.task_id = vg.graph.task.id;
            meta.locator = op.tool;
            meta.source_revision = vg.graph.revision;
            meta.retention = "run";
            ArtifactRecord rec;
            if (store->put(raw, meta, rec)) out.artifact_id = rec.id;
        }
        return out;
    };
}

ProposalOutcome ExecutionCoordinator::run_proposal(const core::Json& proposal) {
    ProposalOutcome out;

    if (!opt_.enabled) {
        out.error = "fabric disabled";
        return out;
    }
    if (!registry_) {
        out.error = "no registry";
        return out;
    }

    // Step 1: parse the proposal. On any error nothing executes (I3: the
    // proposal path never falls back to legacy execution).
    std::vector<std::string> parse_errors;
    ExecutionGraph graph = parse_proposal(proposal, parse_errors);
    if (!parse_errors.empty()) {
        std::string joined;
        for (std::size_t i = 0; i < parse_errors.size(); ++i) {
            if (i) joined += "; ";
            joined += parse_errors[i];
        }
        out.error = "proposal rejected: " + joined;
        core::logbook::emit(core::logbook::Level::Warn, "execution", "proposal.rejected",
                            {{"why", core::logbook::S(joined)}});
        return out;
    }

    const bool resume = !graph.resume_task_id.empty();
    graph.task.id = resume ? graph.resume_task_id : make_task_id("proposal");
    graph.task.workspace = opt_.workspace;
    graph.task.source_revision = opt_.source_revision;
    graph.task.grants = opt_.grants;
    std::set<std::string> pre_committed;
    std::map<std::string, core::Json> prior_results;
    std::uint64_t revision_number = 0;
    std::unique_ptr<Journal> journal;
    if (resume) {
        if (opt_.journal_dir.empty() || !proposal_task_id(graph.task.id)) {
            out.error = "resume requires a runtime proposal id and its durable journal";
            return out;
        }
        const auto dir = std::filesystem::path(opt_.journal_dir) / graph.task.id;
        std::error_code ec;
        const auto status = std::filesystem::symlink_status(dir, ec);
        if (ec || !std::filesystem::is_directory(status)) {
            out.error = "resume_task_id refers to an unknown task run";
            return out;
        }
        JournalOptions options;
        options.repair_torn_tail = false;
        journal = Journal::open(dir, options, &out.error);
        if (!journal) return out;
        const Reconstruction rec = reconstruct(dir);
        const auto it = rec.tasks.find(graph.task.id);
        if (!rec.clean || rec.tasks.size() != 1 || it == rec.tasks.end() ||
            it->second.workspace != graph.task.workspace ||
            it->second.source_revision != graph.task.source_revision) {
            out.error = "resume journal is invalid or belongs to a different workspace or source revision";
            return out;
        }
        const TaskRecord& past = it->second;
        revision_number = std::max<std::uint64_t>(1, past.next_revision);
        const auto find_node = [&](const std::string& id) {
            return std::find_if(graph.nodes.begin(), graph.nodes.end(),
                                [&](const NodeSpec& node) { return node.id == id; });
        };
        for (const auto& [id, record] : past.nodes) {
            if (record.state == NodeState::NeedsRecovery || record.effect_uncertain) {
                out.error = "operator recovery required for node '" + id + "'";
                return out;
            }
            if (record.state != NodeState::Committed) continue;
            const auto node = find_node(id);
            if (node == graph.nodes.end() || record.definition_digest != node_digest(*node)) {
                out.error = "revision removes or alters committed node '" + id + "'";
                return out;
            }
            pre_committed.insert(id);
            prior_results.emplace(id, record.result);
        }
        std::set<std::string> replacements;
        auto expected_criteria = past.acceptance_criteria;
        for (auto& node : graph.nodes) {
            if (pre_committed.count(node.id)) continue;
            const auto same = past.nodes.find(node.id);
            if (node.replaces.empty() && same != past.nodes.end() &&
                same->second.state == NodeState::Failed &&
                same->second.definition_digest != node_digest(node))
                node.replaces = node.id;
            if (node.replaces.empty()) continue;
            const auto old = past.nodes.find(node.replaces);
            if (old == past.nodes.end() || old->second.state != NodeState::Failed ||
                (node.id != node.replaces && find_node(node.replaces) != graph.nodes.end()) ||
                !replacements.insert(node.replaces).second) {
                out.error = "replaces must identify one failed node being replaced";
                return out;
            }
            const auto old_result = "result:" + node.replaces + ":ok";
            for (auto& criterion : expected_criteria)
                if (criterion == old_result) criterion = "result:" + node.id + ":ok";
        }
        auto proposed_criteria = graph.task.acceptance_criteria;
        std::sort(expected_criteria.begin(), expected_criteria.end());
        std::sort(proposed_criteria.begin(), proposed_criteria.end());
        if (expected_criteria != proposed_criteria || past.requested_outcome != graph.task.requested_outcome) {
            out.error = "resume must preserve the outcome and acceptance criteria of the task";
            return out;
        }
    } else {
        for (const auto& node : graph.nodes) {
            if (!node.replaces.empty()) {
                out.error = "replaces requires resume_task_id";
                return out;
            }
        }
    }

    // Step 3: validate. accept_graph resolves tools, scopes, grants, budgets.
    // Failure fails closed: nothing executes.
    Acceptance acc = accept_graph(graph, *registry_, now_ns(), opt_.grant_usage, pre_committed);
    if (!acc.ok) {
        out.error = "validation failed: " + acc.violations[0].code + ": " +
                    acc.violations[0].message;
        core::logbook::emit(core::logbook::Level::Warn, "execution", "proposal.rejected",
                            {{"why", core::logbook::S(out.error)}});
        return out;
    }
    ValidatedGraph vg = *acc.graph;
    if (vg.graph.revision.empty()) vg.graph.revision = vg.digest;

    if (!journal) {
        if (opt_.journal_dir.empty()) {
            out.error = "execution proposals require a durable journal directory";
            return out;
        }
        std::string err;
        journal = open_journal(vg.graph.task.id, err);
        if (!journal) {
            out.error = "execution journal could not be opened: " + err;
            return out;
        }
    }
    Journal* journal_ptr = journal.get();
    out.task_id = vg.graph.task.id;
    if (!opt_.journal_dir.empty())
        out.journal_dir = (std::filesystem::path(opt_.journal_dir) / vg.graph.task.id).string();

    if (journal_ptr) {
        JournalEvent rev;
        rev.task_id = vg.graph.task.id;
        rev.node_id = "";  // task-level
        rev.timestamp_ns = now_ns();
        rev.type = EventType::GraphRevisionAccepted;
        rev.graph_revision = vg.graph.revision;
        core::Json payload = core::json_obj();
        core::obj_set(payload, "revision_number",
                      core::json_num(static_cast<double>(revision_number)));
        core::obj_set(payload, "graph_digest", core::json_str(vg.digest));
        core::obj_set(payload, "resume_task_id", core::json_str(graph.resume_task_id));
        rev.payload = payload;
        const auto recorded = journal_ptr->append_with(rev, Durability::Sync);
        if (!recorded.appended || !recorded.durable) {
            out.error = "graph revision could not be persisted: " + recorded.error;
            return out;
        }
    }

    // The artifact store is enrichment, not a gate.
    std::unique_ptr<ArtifactStore> store;
    if (!opt_.artifact_dir.empty()) {
        std::string err;
        store = ArtifactStore::open(opt_.artifact_dir, &err);
        if (!store) {
            core::logbook::emit(core::logbook::Level::Warn, "execution", "artifact.open_failed",
                                {{"why", core::logbook::S(err)}});
        }
    }

    // Step 5: run the existing Scheduler. The per-node gate (the agent's
    // ToolGate adapted to graph nodes) is consulted in authorize_node before
    // every dispatch (Phase 1 §4.1 step 3).
    ScheduleOptions opt;
    opt.max_parallel = opt_.max_parallel;
    opt.registry_generation = registry_->generation();
    opt.gate = opt_.gate;
    opt.grant_usage = opt_.grant_usage;
    opt.external_cancel = opt_.external_cancel;
    opt.external_cancel2 = opt_.external_cancel2;
    opt.external_cancel3 = opt_.external_cancel3;
    opt.node_gate = opt_.node_gate;
    // W17 (Phase 3): on a resume, the nodes already Committed in a prior round
    // are seeded straight to Committed so their side effects are never re-run.
    opt.pre_committed = std::move(pre_committed);
    opt.prior_results = std::move(prior_results);

    OperationExecutor exec = make_run_executor(vg, journal_ptr, store.get());

    Scheduler sched(vg, journal_ptr, exec, opt);
    const TaskState final_state = sched.run();

    out.scheduled = true;
    out.final_state = task_state_name(final_state);
    out.graph_digest = vg.digest;
    out.terminal_seq = sched.terminal_seq();
    if (!sched.persistence_error().empty()) out.error = sched.persistence_error();
    const auto& states = sched.node_states();
    const auto& results = sched.results();
    const Reconstruction replay = out.terminal_seq ? reconstruct(out.journal_dir) : Reconstruction{};
    const auto task = replay.tasks.find(out.task_id);
    for (std::size_t i = 0; i < states.size(); ++i) {
        const auto& id = vg.graph.nodes[i].id;
        out.node_verdicts.emplace_back(id, node_state_name(states[i]));
        core::Json result = results[i];
        std::uint64_t seq = 0;
        if (task != replay.tasks.end()) {
            const auto node = task->second.nodes.find(id);
            if (node != task->second.nodes.end()) {
                seq = node->second.last_seq;
                if (core::json_dump(result).size() > opt_.artifact_threshold_bytes)
                    result = node->second.result;
            }
        }
        out.node_results.push_back(std::move(result));
        out.node_sequences.push_back(seq);
    }
    out.task_verification = sched.task_verification();
    if (!out.terminal_seq) {
        for (auto& check : out.task_verification)
            std::erase_if(check.obj, [](const auto& field) { return field.first == "journal_seq"; });
    }
    return out;
}

// ---- W16: shared runtime integration helpers ----

namespace {

std::string trim_ws(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t'))
        s.pop_back();
    std::size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    return s.substr(i);
}

bool read_first_line(const std::filesystem::path& p, std::string& out) {
    std::ifstream f(p);
    if (!f.is_open()) return false;
    if (!std::getline(f, out)) return false;
    out = trim_ws(out);
    return !out.empty();
}

}  // anon

std::string resolve_git_revision(const std::string& workspace) {
    if (workspace.empty()) return {};
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path cur = fs::weakly_canonical(fs::path(workspace), ec);
    if (ec || cur.empty()) cur = fs::path(workspace);

    // Walk upward to find the enclosing .git directory or worktree pointer file.
    fs::path gitdir;
    for (;;) {
        const fs::path cand = cur / ".git";
        if (fs::is_directory(cand, ec)) {
            gitdir = cand;
            break;
        }
        if (fs::is_regular_file(cand, ec)) {
            std::string line;
            if (read_first_line(cand, line) && line.rfind("gitdir:", 0) == 0) {
                fs::path target = trim_ws(line.substr(7));
                if (target.is_relative()) target = cur / target;
                gitdir = target;
                break;
            }
        }
        if (cur == cur.parent_path() || cur.empty()) break;
        cur = cur.parent_path();
    }
    if (gitdir.empty()) return {};

    std::string head;
    if (!read_first_line(gitdir / "HEAD", head)) return {};
    if (head.rfind("ref:", 0) == 0) {
        const std::string ref_name = trim_ws(head.substr(4));
        std::string rev;
        if (read_first_line(gitdir / ref_name, rev)) return rev.substr(0, 64);
        // Check commondir (worktree) and packed-refs.
        fs::path common = gitdir;
        std::string cdir;
        if (read_first_line(gitdir / "commondir", cdir)) {
            fs::path cp(cdir);
            common = cp.is_relative() ? (gitdir / cp) : cp;
        }
        if (read_first_line(common / ref_name, rev)) return rev.substr(0, 64);
        std::ifstream packed(common / "packed-refs");
        std::string line;
        while (std::getline(packed, line)) {
            if (line.empty() || line[0] == '#' || line[0] == '^') continue;
            const auto sp = line.find(' ');
            if (sp != std::string::npos && trim_ws(line.substr(sp + 1)) == ref_name) {
                return trim_ws(line.substr(0, sp)).substr(0, 64);
            }
        }
        return {};
    }
    return head.substr(0, 64);
}

ExecutionProfile parse_execution_profile(const std::string& name) {
    std::string low = name;
    std::transform(low.begin(), low.end(), low.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (low == "sandboxed") return ExecutionProfile::Sandboxed;
    if (low == "restricted") return ExecutionProfile::Restricted;
    return ExecutionProfile::Full;
}

std::vector<CapabilityGrant> parse_fabric_grants(const core::Json* list,
                                                 const std::string& workspace) {
    std::vector<CapabilityGrant> out;
    if (!list || list->type != core::Json::Arr) return out;
    for (const auto& sp : list->arr) {
        if (!sp || sp->type != core::Json::Obj) continue;
        const core::Json* cap = core::json_get(*sp, "capability");
        const core::Json* scope = core::json_get(*sp, "resource_scope");
        if (!cap || cap->type != core::Json::Str || cap->str.empty()) {
            core::logbook::emit(core::logbook::Level::Warn, "execution", "config.grant_skipped",
                                {{"why", core::logbook::S("missing capability")}});
            continue;
        }
        if (!scope || scope->type != core::Json::Str || scope->str.empty()) {
            core::logbook::emit(core::logbook::Level::Warn, "execution", "config.grant_skipped",
                                {{"capability", core::logbook::S(cap->str)},
                                 {"why", core::logbook::S("missing resource_scope")}});
            continue;
        }
        CapabilityGrant gr;
        gr.capability = cap->str;
        if ((scope->str == "$workspace" || scope->str == ".") && !workspace.empty()) {
            gr.resource_scope = workspace;
        } else {
            gr.resource_scope = scope->str;
        }
        // Config grants are authored by the operator in config.yaml.
        gr.issuer = "operator";
        if (const core::Json* exp = core::json_get(*sp, "expires_at_ns");
            exp && exp->type == core::Json::Num && exp->num >= 0.0) {
            gr.expires_at_ns = static_cast<std::uint64_t>(exp->num);
        }
        if (const core::Json* bud = core::json_get(*sp, "budget");
            bud && bud->type == core::Json::Num && bud->num >= 0.0) {
            gr.budget = static_cast<std::uint64_t>(bud->num);
        }
        out.push_back(std::move(gr));
    }
    return out;
}

std::vector<CapabilityGrant> narrow_child_grants(
    const std::vector<CapabilityGrant>& parent_grants,
    const std::vector<std::uint64_t>& parent_usage,
    const std::vector<std::string>& allowed_toolsets,
    const std::string& workspace) {
    auto has_toolset = [&](const char* name) {
        return std::find(allowed_toolsets.begin(), allowed_toolsets.end(), name) !=
               allowed_toolsets.end();
    };
    const bool allow_file = has_toolset("file");
    const bool allow_term = has_toolset("terminal");

    std::vector<CapabilityGrant> child;
    for (std::size_t i = 0; i < parent_grants.size(); ++i) {
        const auto& pg = parent_grants[i];
        if (!is_trusted_issuer(pg.issuer)) continue;

        const bool is_fs = pg.capability == "files.write" ||
                           pg.capability.rfind("files.write:", 0) == 0 ||
                           pg.capability == "files.read" ||
                           pg.capability.rfind("files.read:", 0) == 0;
        const bool is_proc = pg.capability == "process.spawn" ||
                             pg.capability.rfind("process.spawn:", 0) == 0;
        const bool is_ext = pg.capability == "ext.write" ||
                            pg.capability.rfind("ext.write:", 0) == 0;

        // Drop capabilities outside the child's narrowed toolsets; children
        // never inherit external mutation authority (e.g. parent todo/remote).
        if (is_ext) continue;
        if (is_fs && !allow_file) continue;
        if (is_proc && !allow_term) continue;
        if (!is_fs && !is_proc) continue;

        // Carry only remaining budget; an exhausted parent grant yields none.
        CapabilityGrant cg = pg;
        cg.issuer = "parent_task";
        if (pg.budget > 0) {
            const std::uint64_t used = (i < parent_usage.size()) ? parent_usage[i] : 0;
            if (used >= pg.budget) continue;
            cg.budget = pg.budget - used;
        }
        // Narrow unrestricted wildcard scope down to workspace when known.
        if (cg.resource_scope == "*" && !workspace.empty()) {
            cg.resource_scope = workspace;
        }
        child.push_back(std::move(cg));
    }
    return child;
}

// ---- W17 (Phase 1): the proposal tool ----

tools::ToolEntry proposal_tool_entry() {
    using dd::core::Json;
    using dd::core::arr_push;
    using dd::core::json_arr;
    using dd::core::json_obj;
    using dd::core::json_str;
    using dd::core::obj_set;

    // Parameter-schema helpers. The key set below is exactly
    // proposal_accepted_keys() (validate.cpp); the schema-parity test asserts
    // the two agree so the tool schema and parse_proposal cannot drift.
    auto str_param = [](const std::string& desc) {
        Json p = json_obj();
        obj_set(p, "type", json_str("string"));
        obj_set(p, "description", json_str(desc));
        return p;
    };
    auto str_array_param = [](const std::string& desc) {
        Json p = json_obj();
        obj_set(p, "type", json_str("array"));
        Json items = json_obj();
        obj_set(items, "type", json_str("string"));
        obj_set(p, "items", items);
        obj_set(p, "description", json_str(desc));
        return p;
    };
    auto budget_obj = []() {
        Json b = json_obj();
        obj_set(b, "type", json_str("object"));
        Json props = json_obj();
        for (const char* k : {"wall_ms", "max_output_bytes", "max_parallel", "max_retries"}) {
            Json ip = json_obj();
            obj_set(ip, "type", json_str("integer"));
            obj_set(ip, "description", json_str(std::string("budget: ") + k));
            obj_set(props, k, ip);
        }
        obj_set(b, "properties", props);
        return b;
    };

    // task object (grants deliberately absent: rejected, I2)
    Json task_props = json_obj();
    obj_set(task_props, "id", str_param("task id; overwritten runtime-side (I2), any value ignored"));
    obj_set(task_props, "workspace", str_param("workspace; overwritten runtime-side (I2)"));
    obj_set(task_props, "requested_outcome", str_param("what success looks like"));
    obj_set(task_props, "source_revision", str_param("source revision; overwritten runtime-side (I2)"));
    obj_set(task_props, "constraints", str_array_param("constraints on the run"));
    obj_set(task_props, "acceptance_criteria", str_array_param(
        "Use task:all_committed, result:<node_id>:ok, invariant:file_exists:<path>, "
        "or invariant:file_contains:<path>||<text>."));
    obj_set(task_props, "inputs", str_array_param("task inputs"));
    obj_set(task_props, "budget", budget_obj());
    Json task = json_obj();
    obj_set(task, "type", json_str("object"));
    obj_set(task, "properties", task_props);
    Json task_req = json_arr();
    arr_push(task_req, json_str("acceptance_criteria"));
    obj_set(task, "required", task_req);

    // node object
    Json node_props = json_obj();
    obj_set(node_props, "id", str_param("node id"));
    obj_set(node_props, "depends_on", str_array_param("node ids this depends on"));
    obj_set(node_props, "tool", str_param("registered tool name"));
    Json arguments = json_obj();
    obj_set(arguments, "description", json_str("tool arguments (JSON object)"));
    obj_set(node_props, "arguments", arguments);
    obj_set(node_props, "inputs", str_array_param("node inputs"));
    obj_set(node_props, "acceptance_checks", str_array_param(
        "Required on terminal nodes. Use result:ok or a shell-free file invariant."));
    obj_set(node_props, "budget", budget_obj());
    Json verification = json_obj();
    obj_set(verification, "type", json_str("boolean"));
    obj_set(verification, "description", json_str("Marks an authorized operation collecting task evidence."));
    obj_set(node_props, "verification", verification);
    obj_set(node_props, "replaces", str_param("Failed node id replaced by this node on resume."));
    Json node = json_obj();
    obj_set(node, "type", json_str("object"));
    obj_set(node, "properties", node_props);
    Json node_req = json_arr();
    arr_push(node_req, json_str("id"));
    arr_push(node_req, json_str("tool"));
    obj_set(node, "required", node_req);

    Json nodes = json_obj();
    obj_set(nodes, "type", json_str("array"));
    obj_set(nodes, "items", node);
    obj_set(nodes, "description", json_str("the execution graph nodes"));

    Json props = json_obj();
    obj_set(props, "task", task);
    obj_set(props, "nodes", nodes);
    obj_set(props, "revision", str_param("graph revision (optional)"));
    // W17 (Phase 3): resume an existing task run. The runtime reconstructs the
    // committed nodes from the journal under this id and skips them.
    obj_set(props, "resume_task_id",
            str_param("id of a prior task run to resume (optional); committed nodes are "
                      "reconstructed from the journal and not re-run"));

    Json required = json_arr();
    arr_push(required, json_str("task"));
    arr_push(required, json_str("nodes"));

    Json parameters = json_obj();
    obj_set(parameters, "type", json_str("object"));
    obj_set(parameters, "properties", props);
    obj_set(parameters, "required", required);

    Json schema = json_obj();
    obj_set(schema, "description", json_str(
        "Submit an execution graph to the execution fabric. The graph is validated, "
        "authorized against the operator's grants, and run through the scheduler; the "
        "result is a structured verdict (task id, final state, per-node verdicts). "
        "Trusted fields (task.id, workspace, source_revision, grants) are set "
        "runtime-side and any model-supplied value is ignored or rejected."));
    obj_set(schema, "parameters", parameters);

    tools::ToolEntry e;
    e.name = kProposalToolName;
    e.description = "Submit an execution graph to the execution fabric (internal).";
    e.schema = schema;
    // Defensive stub: the agent intercepts the call by name before registry
    // dispatch (Agent::execute_tool_calls), so this handler never runs in
    // production. It exists so the entry is well-formed.
    e.handler = [](const Json&) {
        return R"({"error":"internal: the proposal tool is intercepted before registry dispatch"})";
    };
    return e;
}

void register_proposal_tool(tools::ToolRegistry& reg, bool fabric_enabled) {
    // A1: the tool is absent from the registry when the fabric is off, present
    // when on. Both registration sites call this so the guard cannot drift.
    if (!fabric_enabled) return;
    reg.register_tool(proposal_tool_entry());
}

}  // namespace execution
}  // namespace dd