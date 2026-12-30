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
    g.task.acceptance_criteria = {"all calls returned a result"};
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
    Journal* journal_ptr = nullptr;
    if (!opt_.journal_dir.empty()) {
        const std::filesystem::path jdir =
            std::filesystem::path(opt_.journal_dir) / vg.graph.task.id;
        std::string err;
        journal = Journal::open(jdir, {}, &err);
        if (!journal) {
            return fail_closed("execution journal could not be opened: " + err);
        }
        journal_ptr = journal.get();
    }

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

    const ExecutionProfile proc_profile =
        required_process_profile(vg.graph.task.grants, opt_.process_profile);

    OperationExecutor exec = [this, &store, &vg, journal_ptr,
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

}  // namespace execution
}  // namespace dd