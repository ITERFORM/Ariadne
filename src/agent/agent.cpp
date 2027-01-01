// src/agent/agent.cpp — the agent run loop + faithful helpers.
#include "dd/agent/agent.hpp"
#include "dd/agent/iteration_budget.hpp"
#include "dd/agent/tape_window.hpp"
#include "dd/core/message.hpp"
#include "dd/core/json.hpp"
#include "dd/core/logbook.hpp"
#include "dd/execution/coordinator.hpp"
#include "dd/tools/registry.hpp"
#include "dd/tools/contract.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <thread>
#include <vector>

namespace dd {
namespace agent {

namespace {
constexpr int kBlankReplyRetries = 2;   // how many times an empty reply is asked for again
constexpr int kCutReplyContinuations = 3;   // how many times a reply cut off mid-sentence is asked to go on
constexpr int MAX_TOOL_WORKERS = 8;

// The model ran out of output budget mid-arguments: the call must NOT run
// (a cut write_file would store half a file), so answer as a tool error the
// model can act on; the turn keeps going.
std::string bad_args_json(const core::Json& args, bool repaired) {
    if (repaired && args.type == core::Json::Obj)
        return "{\"error\":\"Tool arguments were cut off by the model's output budget. Retry with a smaller payload: write the file in pieces.\"}";
    return "{\"error\":\"Tool arguments are not valid JSON.\"}";
}

// W17 (Phase 1): render a proposal run's structured verdict as the tool result.
// Every field is runtime-side truth (task id, final state, per-node verdicts,
// journal location); nothing here is model authored. `error` non-empty means the
// proposal was rejected or failed and nothing was executed (I3).
std::string format_proposal_result(const execution::ProposalOutcome& out) {
    core::Json j = core::json_obj();
    if (!out.error.empty()) core::obj_set(j, "error", core::json_str(out.error));
    else if (out.scheduled && out.final_state != "succeeded")
        core::obj_set(j, "error", core::json_str("execution graph ended " + out.final_state));
    core::obj_set(j, "ok", core::json_bool(out.final_state == "succeeded" && out.error.empty()));
    if (!out.task_id.empty()) core::obj_set(j, "task_id", core::json_str(out.task_id));
    if (!out.final_state.empty()) core::obj_set(j, "final_state", core::json_str(out.final_state));
    if (!out.journal_dir.empty()) core::obj_set(j, "journal_dir", core::json_str(out.journal_dir));
    core::obj_set(j, "scheduled", core::json_bool(out.scheduled));
    if (out.terminal_seq)
        core::obj_set(j, "terminal_seq", core::json_str(std::to_string(out.terminal_seq)));
    if (!out.graph_digest.empty()) core::obj_set(j, "graph_digest", core::json_str(out.graph_digest));
    core::Json verdicts = core::json_arr();
    for (std::size_t i = 0; i < out.node_verdicts.size(); ++i) {
        const auto& nv = out.node_verdicts[i];
        core::Json v = core::json_obj();
        if (out.node_sequences[i])
            core::obj_set(v, "journal_seq", core::json_str(std::to_string(out.node_sequences[i])));
        if (out.node_results[i].type != core::Json::Null)
            core::obj_set(v, "result", out.node_results[i]);
        core::obj_set(v, "node", core::json_str(nv.first));
        core::obj_set(v, "state", core::json_str(nv.second));
        core::arr_push(verdicts, v);
    }
    core::obj_set(j, "node_verdicts", std::move(verdicts));
    // W17 (Phase 3): the round-result payload carries evidence references —
    // the task-level verification outcomes (Phase 2) — so the agent can see
    // which acceptance criteria passed and on what evidence, and correct or
    // replan through the existing run_loop().
    if (!out.task_verification.empty()) {
        core::Json verification = core::json_arr();
        for (const auto& outcome : out.task_verification) {
            core::arr_push(verification, outcome);
        }
        core::obj_set(j, "task_verification", std::move(verification));
    }
    return core::json_dump(j);
}
}  // anon

// ---- should_parallelize (run_agent.py:305) ----
// A parallel batch is supervised execution: the calls run side by side with no
// human between the model and the effect. So a call joins the batch only when
// its declared contract says it may (effect, retry and parallel class all
// known), and the batch is refused on resource conflict, not on tool name.
bool should_parallelize(const std::vector<core::ToolCall>& calls, tools::ToolRegistry* reg) {
    if (calls.size() <= 1) return false;
    if (!reg) return false;

    std::vector<tools::ResourceScope> taken;
    for (const auto& tc : calls) {
        const tools::ToolContract c = reg->contract_of(tc.name);
        if (!c.supervised_ok()) return false;
        if (c.parallel == tools::Parallel::Exclusive) return false;

        bool repaired = false;
        const core::Json args = core::json_parse_args(tc.arguments, repaired);
        if (args.type != core::Json::Obj || repaired) return false;  // bad/cut args -> run it alone

        const std::string toolset = reg->get_toolset_for_tool(tc.name);
        const tools::ResourceScope scope =
            tools::resolve_scope(c, tc.name, toolset, args);
        if (!scope.resolved) return false;
        // A tool that claims to be path-scoped but named no path told us
        // nothing about what it touches: run it alone.
        if (c.parallel == tools::Parallel::PathScoped && scope.paths.empty()) return false;
        for (const auto& t : taken)
            if (tools::scopes_conflict(scope, t)) return false;
        taken.push_back(scope);
    }
    return true;
}

// ---- dedup_tool_calls (run_agent.py:5507) ----
std::vector<core::ToolCall> dedup_tool_calls(const std::vector<core::ToolCall>& calls) {
    std::vector<core::ToolCall> out;
    std::vector<std::pair<std::string, std::string>> seen;
    for (const auto& tc : calls) {
        std::pair<std::string, std::string> key{tc.name, tc.arguments};
        bool dup = false;
        for (const auto& s : seen) if (s == key) { dup = true; break; }
        if (!dup) { seen.push_back(key); out.push_back(tc); }
    }
    return out;
}

// ---- cap_delegate_calls (run_agent.py:5477) ----
std::vector<core::ToolCall> cap_delegate_calls(const std::vector<core::ToolCall>& calls, int max_children) {
    int delegates = 0;
    for (const auto& tc : calls) if (tc.name == "delegate_task") ++delegates;
    if (delegates <= max_children) return calls;
    std::vector<core::ToolCall> out;
    int kept = 0;
    for (const auto& tc : calls) {
        if (tc.name == "delegate_task") {
            if (kept < max_children) { out.push_back(tc); ++kept; }
        } else {
            out.push_back(tc);
        }
    }
    return out;
}

// ---- get_budget_warning (run_agent.py:9524) ----
std::string get_budget_warning(int api_call_count, int max_iterations,
                               double warn_threshold, double caution_threshold) {
    if (max_iterations <= 0) return "";
    double progress = static_cast<double>(api_call_count) / max_iterations;
    int remaining = max_iterations - api_call_count;
    if (progress >= warn_threshold)
        return "[BUDGET WARNING: Iteration " + std::to_string(api_call_count) + "/" +
               std::to_string(max_iterations) + ". Only " + std::to_string(remaining) +
               " iteration(s) left. Provide your final response NOW. No more tool calls unless absolutely critical.]";
    if (progress >= caution_threshold)
        return "[BUDGET: Iteration " + std::to_string(api_call_count) + "/" +
               std::to_string(max_iterations) + ". " + std::to_string(remaining) +
               " iterations left. Start consolidating your work.]";
    return "";
}


// ---- execute_tool_calls (run_agent.py:8880) ----
// Every call of the assistant message gets exactly one result: run, refused by the gate, or cancelled by an interrupt
// (the calls not yet started when the flag is set). A call that has started finishes.
void Agent::execute_tool_calls(const core::Message& assistant, TapeWindow& window, int api_call_count) {
    const std::vector<core::ToolCall>& calls = assistant.tool_calls;
    const size_t n = calls.size();
    std::vector<std::string> results(n);
    std::vector<int64_t> durs(n, 0);   // wall time per call; 0 where the call never ran (cancelled, vetoed, fabric)
    const auto cancelled = [](const core::ToolCall& tc) {
        return "[Tool execution cancelled — " + tc.name + " was skipped due to user interrupt]";
    };

    // If an interrupt is already pending, cancel every call up front without
    // firing tripwires or entering either the fabric or the legacy dispatcher.
    if (is_cancelled()) {
        for (size_t i = 0; i < n; ++i) {
            core::Message tm;
            tm.role = "tool";
            tm.content = cancelled(calls[i]);
            tm.tool_call_id = calls[i].id;
            core::extract_tool_images(tm);
            window.push(tm);
            if (step_hook) step_hook(tm);
        }
        (void)api_call_count;
        return;
    }

    // W12: a gate (tripwires, policy) decides ONCE up front, in call order,
    // before either supervised execution or the legacy path runs. Both paths
    // consume the exact same decisions, so tripwires cannot be bypassed and
    // once-only rules never fire twice.
    std::vector<std::optional<std::string>> vetoed(n);
    if (gate)
        for (size_t i = 0; i < n; ++i) vetoed[i] = gate->veto(calls[i]);

    // A gate itself may request an interrupt; honour it before dispatching
    // into either the fabric or the legacy path.
    if (is_cancelled()) {
        for (size_t i = 0; i < n; ++i) {
            core::Message tm;
            tm.role = "tool";
            tm.content = cancelled(calls[i]);
            tm.tool_call_id = calls[i].id;
            core::extract_tool_images(tm);
            window.push(tm);
            if (step_hook) step_hook(tm);
        }
        (void)api_call_count;
        return;
    }

    // W17 (Phase 1): the proposal tool is intercepted here, before registry
    // dispatch. It carries a full execution graph and is routed to
    // ExecutionCoordinator::run_proposal; it is never dispatched through the
    // registry and never falls back to legacy execution (I3). Calls that are
    // not proposals keep the exact W7/W12/W16 fabric-then-legacy behaviour
    // below, extracted into run_batch so the proposal path can exclude its own
    // calls from it.
    const bool can_intercept = fabric_enabled && registry;
    std::vector<size_t> proposal_idx, other_idx;
    for (size_t i = 0; i < n; ++i) {
        if (can_intercept && calls[i].name == execution::kProposalToolName)
            proposal_idx.push_back(i);
        else
            other_idx.push_back(i);
    }

    last_fabric_decline_reason.clear();
    last_fabric_refused = false;

    // The normal path: process a batch of calls through the execution fabric
    // (when enabled) or the legacy dispatcher. Fills `out` and `out_durs`
    // (parallel to `in_calls`/`in_vetoed`). This is the original fabric/legacy
    // logic, extracted verbatim so behaviour is unchanged for non-proposal
    // batches.
    auto run_batch = [&](const std::vector<core::ToolCall>& in_calls,
                         const std::vector<std::optional<std::string>>& in_vetoed,
                         std::vector<std::string>& out, std::vector<int64_t>& out_durs) {
        const size_t m = in_calls.size();
        if (m == 0) return;

        // W7/W12/W16: try the execution coordinator first. Propagate workspace,
        // source_revision, grants, budgets, isolation profile, and cancellation
        // flags; expose decline and refusal reasons explicitly.
        if (fabric_enabled && registry) {
            if (fabric_grant_usage_.size() != fabric_grants.size())
                fabric_grant_usage_.assign(fabric_grants.size(), 0);
            std::string ws = fabric_workspace;
            if (ws.empty()) {
                std::error_code ec;
                ws = std::filesystem::current_path(ec).string();
            }
            execution::CoordinatorOptions opt;
            opt.enabled = true;
            opt.max_parallel = static_cast<uint32_t>(fabric_max_parallel);
            opt.workspace = ws;
            opt.source_revision = fabric_source_revision;
            opt.grants = fabric_grants;
            opt.grant_usage = &fabric_grant_usage_;
            opt.pre_vetoed = in_vetoed;
            opt.process_profile = fabric_process_profile;
            opt.external_cancel = &interrupt_requested;
            opt.external_cancel2 = external_cancel;
            opt.external_cancel3 = external_cancel2;
            // W10: the durable trace and bounded resource-aware scheduling.
            opt.journal_dir = fabric_journal_dir;
            opt.artifact_dir = fabric_artifact_dir;
            opt.gate.enabled = fabric_resource_gate;
            opt.gate.mem_available_floor_mb = fabric_mem_floor_mb;
            opt.gate.min_parallel = static_cast<uint32_t>(fabric_min_parallel);
            execution::ExecutionCoordinator coordinator(registry, opt);
            auto coord_result = coordinator.run(in_calls);
            if (coord_result.handled) {
                if (coord_result.refused) {
                    last_fabric_refused = true;
                    last_fabric_decline_reason = coord_result.decline_reason;
                    if (fabric_notice_hook) fabric_notice_hook(coord_result.decline_reason, true);
                }
                // The coordinator handled (or failed closed on) the batch.
                for (size_t i = 0; i < m; ++i) out[i] = coord_result.results[i];
                return;
            }
            // Only unclassified tools decline here; expose the reason explicitly.
            last_fabric_decline_reason = coord_result.decline_reason;
            core::logbook::emit(core::logbook::Level::Info, "execution", "fabric.declined",
                                {{"reason", core::logbook::S(coord_result.decline_reason)},
                                 {"workspace", core::logbook::S(ws)},
                                 {"source_revision", core::logbook::S(fabric_source_revision)},
                                 {"calls", core::logbook::N(static_cast<double>(m))}});
            if (fabric_notice_hook) fabric_notice_hook(coord_result.decline_reason, false);
        }

        const auto run_one = [&](size_t i) {
            const auto t0 = std::chrono::steady_clock::now();
            bool repaired = false;
            const core::Json args = core::json_parse_args(in_calls[i].arguments, repaired);
            if (registry && (repaired || args.type != core::Json::Obj))
                out[i] = bad_args_json(args, repaired);
            else
                out[i] = registry ? registry->dispatch(in_calls[i].name, args)
                                  : core::json_dump(core::json_obj({{"error", std::make_shared<core::Json>(core::json_str("Unknown tool: " + in_calls[i].name))}}));
            out_durs[i] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        };

        if (should_parallelize(in_calls, registry)) {
            for (size_t i = 0; i < m;) {
                const size_t batch = std::min<size_t>(MAX_TOOL_WORKERS, m - i);
                std::vector<std::thread> workers;
                for (size_t k = 0; k < batch; ++k) {
                    const size_t idx = i + k;
                    if (is_cancelled()) {
                        out[idx] = cancelled(in_calls[idx]);
                        continue;
                    }
                    if (in_vetoed[idx]) {
                        out[idx] = *in_vetoed[idx];
                        continue;
                    }
                    workers.emplace_back([&, idx] {
                        if (is_cancelled()) out[idx] = cancelled(in_calls[idx]);
                        else run_one(idx);
                    });
                }
                for (auto& t : workers) t.join();
                i += batch;
            }
        } else {
            for (size_t i = 0; i < m; ++i) {
                if (is_cancelled()) {
                    out[i] = cancelled(in_calls[i]);
                    continue;
                }
                if (in_vetoed[i]) {
                    out[i] = *in_vetoed[i];
                    continue;
                }
                run_one(i);
                if (tool_delay > 0 && i + 1 < m) {   // slices, so an interrupt ends the wait within one
                    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(tool_delay);
                    while (!is_cancelled() && std::chrono::steady_clock::now() < end)
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
            }
        }
    };

    // W17 (Phase 1): run the proposal calls. Each gets exactly one result
    // carrying the original call_id (I1); none is dispatched through the
    // registry and none falls back to legacy (I3). The per-node gate adapts the
    // agent's ToolGate to graph nodes (Phase 1 §4.1 step 3); the batch path
    // gates every call top-level, so it never sets node_gate.
    if (!proposal_idx.empty()) {
        if (fabric_grant_usage_.size() != fabric_grants.size())
            fabric_grant_usage_.assign(fabric_grants.size(), 0);
        execution::CoordinatorOptions popt;
        popt.enabled = true;
        popt.max_parallel = static_cast<uint32_t>(fabric_max_parallel);
        {
            std::string ws = fabric_workspace;
            if (ws.empty()) {
                std::error_code ec;
                ws = std::filesystem::current_path(ec).string();
            }
            popt.workspace = ws;
        }
        popt.source_revision = fabric_source_revision;
        popt.grants = fabric_grants;
        popt.grant_usage = &fabric_grant_usage_;
        popt.process_profile = fabric_process_profile;
        popt.external_cancel = &interrupt_requested;
        popt.external_cancel2 = external_cancel;
        popt.external_cancel3 = external_cancel2;
        popt.journal_dir = fabric_journal_dir;
        popt.artifact_dir = fabric_artifact_dir;
        popt.gate.enabled = fabric_resource_gate;
        popt.gate.mem_available_floor_mb = fabric_mem_floor_mb;
        popt.gate.min_parallel = static_cast<uint32_t>(fabric_min_parallel);
        if (gate) {
            popt.node_gate = [this](const execution::NodeSpec& node) -> std::string {
                core::ToolCall tc;
                tc.name = node.operation.tool;
                tc.arguments = core::json_dump(node.operation.arguments);
                if (auto v = gate->veto(tc)) return *v;
                return {};
            };
        }
        execution::ExecutionCoordinator coordinator(registry, popt);
        for (size_t idx : proposal_idx) {
            if (is_cancelled()) {
                results[idx] = cancelled(calls[idx]);
                continue;
            }
            if (vetoed[idx]) {
                results[idx] = *vetoed[idx];
                continue;
            }
            bool repaired = false;
            const core::Json args = core::json_parse_args(calls[idx].arguments, repaired);
            if (repaired || args.type != core::Json::Obj) {
                results[idx] = bad_args_json(args, repaired);
                continue;
            }
            const auto t0 = std::chrono::steady_clock::now();
            execution::ProposalOutcome out = coordinator.run_proposal(args);
            durs[idx] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            results[idx] = format_proposal_result(out);
            if (fabric_outcomes && out.terminal_seq && out.error.empty() &&
                !out.task_verification.empty()) {
                know::Event event;
                const bool success = out.final_state == "succeeded";
                event.type = success ? know::Event::Type::TaskVerifiedSuccess
                                     : know::Event::Type::TaskVerifiedFailure;
                event.ts_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
                event.task.emplace();
                event.task->task_id = out.task_id;
                event.task->journal_dir = out.journal_dir;
                event.task->journal_seq = std::to_string(out.terminal_seq);
                event.task->graph_digest = out.graph_digest;
                event.task->all_passed = success;
                event.task->final_state = out.final_state;
                fabric_outcomes->emit(std::move(event));
            }
        }
    }

    // The remaining (non-proposal) calls run through the normal path.
    if (!other_idx.empty()) {
        std::vector<core::ToolCall> other_calls;
        std::vector<std::optional<std::string>> other_vetoed;
        other_calls.reserve(other_idx.size());
        other_vetoed.reserve(other_idx.size());
        for (size_t idx : other_idx) {
            other_calls.push_back(calls[idx]);
            other_vetoed.push_back(vetoed[idx]);
        }
        std::vector<std::string> other_results(other_calls.size());
        std::vector<int64_t> other_durs(other_calls.size(), 0);
        run_batch(other_calls, other_vetoed, other_results, other_durs);
        for (size_t k = 0; k < other_idx.size(); ++k) {
            results[other_idx[k]] = other_results[k];
            durs[other_idx[k]] = other_durs[k];
        }
    }

    for (size_t i = 0; i < n; ++i) {
        core::Message tm;
        tm.role = "tool";
        tm.content = results[i];
        tm.tool_call_id = calls[i].id;
        tm.duration_ms = durs[i];
        core::extract_tool_images(tm);
        window.push(tm);
        if (step_hook) step_hook(tm);
    }
    (void)api_call_count;
}

namespace {
// The ephemeral prompt rides every call exactly once and is never stored in `messages`,
// unless the context engine takes it (take_ephemeral). An engine that does not goes on
// with it after the rendered payload. That is cheap only where the server can cut its KV
// back to any token. A hybrid model's engine restores a checkpoint, and its turn checkpoint
// sits behind this message, so every call re-reads from an older one. Without an engine
// the payload is rebuilt anyway, so it sits behind the standing system prompt.
void attach_ephemeral(std::vector<core::Message>& payload, const std::string& prompt,
                      bool under_tape, bool standing_system) {
    if (prompt.empty()) return;
    core::Message ep;
    // A user turn, not a second system message: a template may require the system role to be
    // messages[0] (Qwen3.5 raises "System message must be at the beginning." otherwise, and the
    // server answers 500), and this block is an instruction, not the standing prompt.
    ep.role = "user";
    ep.content = prompt;
    if (under_tape) payload.push_back(ep);
    else payload.insert(payload.begin() + (standing_system ? 1 : 0), ep);
}
}  // namespace

// ---- handle_max_iterations (run_agent.py:9617) ----
std::string Agent::handle_max_iterations(TapeWindow& window, int api_call_count) {
    (void)api_call_count;
    core::Message req;
    req.role = "user";
    req.content = "You've reached the maximum number of tool-calling iterations allowed. "
                  "Please provide a final response summarizing what you've found and accomplished so far, "
                  "without calling any more tools.";
    if (llm) window.push(req);   // only record on the tape when a summary call will actually run

    if (!llm) return "I reached the iteration limit and couldn't generate a summary.";
    try {
        core::Json tools = core::json_arr();  // no tools on the summary call
        std::vector<core::Message> sent = window.payload();   // req is already in the window
        if (context) {   // the tape plus the request: everything before it is already cached
            const bool kept = context->take_ephemeral(ephemeral_system_prompt);
            sent = context->payload();
            if (!kept) attach_ephemeral(sent, ephemeral_system_prompt, true, false);
            sent.push_back(req);
            tools = context->tools();   // unchanged, or the server re-reads the whole prefix
        } else {
            attach_ephemeral(sent, ephemeral_system_prompt, false, !system_prompt.empty());
        }
        core::Message summary = llm->chat(sent, tools);
        std::string text = summary.content;
        if (!text.empty()) {
            core::Message am;
            am.role = "assistant";
            am.content = text;
            am.finish_reason = "stop";
            window.push(am);
            if (context) context->on_assistant(am);
            return text;
        }
        if (summary.has_tool_calls()) {
            std::string names;
            for (const auto& tc : summary.tool_calls) names += (names.empty() ? "" : ", ") + tc.name;
            return "I reached the maximum iterations (" + std::to_string(max_iterations) +
                   ") and the model tried to call tools (" + names + ") instead of summarising: no summary was produced.";
        }
        return "I reached the iteration limit and couldn't generate a summary.";
    } catch (const std::exception& e) {
        return "I reached the maximum iterations (" + std::to_string(max_iterations) +
               ") but couldn't summarize. Error: " + e.what();
    } catch (...) {
        return "I reached the maximum iterations (" + std::to_string(max_iterations) +
               ") but couldn't summarize. Error: transport failure";
    }
}

// ---- run loop (run_agent.py:10202) ----
// Whatever ends the turn, the engine's turn is closed once: a call that throws (an Esc during generation) included.
std::string Agent::run(const std::string& user_message) {
    // The turn's two ends. A turn is the unit an operator reasons in, so both lines are info: the
    // question's size and the budget on the way in, the iterations, the wait and the cut on the way
    // out. A delegate child logs here too, and `depth` is what tells the two apart.
    using namespace dd::core;
    const auto t0 = std::chrono::steady_clock::now();
    logbook::emit(logbook::Level::Info, "agent", "turn.start",
                  {{"model", logbook::S(model)}, {"in_bytes", logbook::N(static_cast<double>(user_message.size()))},
                   {"prompt_bytes", logbook::N(static_cast<double>(system_prompt.size()))},
                   {"max_iterations", logbook::N(static_cast<double>(max_iterations))},
                   {"depth", logbook::N(static_cast<double>(delegate_depth))},
                   {"prompt", logbook::S(logbook::head(user_message, 300))}});
    if (context) context->begin_turn(user_message);
    bool interrupted = false;
    std::string final_response;
    try {
        final_response = run_loop(user_message, interrupted);
    } catch (...) {
        logbook::emit(logbook::Level::Error, "agent", "turn.throw",
                      {{"ms", logbook::N(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count())},
                       {"iterations", logbook::N(static_cast<double>(api_call_count))},
                       {"depth", logbook::N(static_cast<double>(delegate_depth))}});
        if (context) {
            try {
                context->end_turn("", true);
            } catch (...) {
            }
        }
        throw;
    }
    logbook::emit(logbook::Level::Info, "agent", "turn.end",
                  {{"ms", logbook::N(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count())},
                   {"iterations", logbook::N(static_cast<double>(api_call_count))},
                   {"out_bytes", logbook::N(static_cast<double>(final_response.size()))},
                   {"cut", logbook::B(interrupted || is_cancelled())}, {"depth", logbook::N(static_cast<double>(delegate_depth))},
                   {"reply", logbook::S(logbook::head(final_response, 400))}});
    if (context) context->end_turn(final_response, interrupted || is_cancelled());
    return final_response;
}

std::string Agent::run_loop(const std::string& user_message, bool& interrupted) {
    // The window is the loop's transcript: the tape it sends when there is no engine, and the
    // loop's mirror of the tape when there is one. It owns the messages.
    TapeWindow window;
    if (!system_prompt.empty()) {
        core::Message sys;
        sys.role = "system";
        sys.content = system_prompt;
        window.push(std::move(sys));
    }
    {
        core::Message um;
        um.role = "user";
        um.content = user_message;
        window.push(std::move(um));
    }

    budget = std::make_unique<IterationBudget>(max_iterations);
    api_call_count = 0;
    std::string final_response;
    int blank_replies = 0;   // replies that answered nothing; retried while the turn has tries left
    int cut_replies = 0;     // replies the budget cut off mid-sentence; asked to go on while tries remain
    bool held_once = false;  // the engine held a draft back once (the recall it was owed landed): never twice

    while (api_call_count < max_iterations && budget->remaining() > 0) {
        if (is_cancelled()) { interrupted = true; break; }

        if (!budget->consume()) {
            if (!quiet_mode)
                std::cerr << "\nIteration budget exhausted (" << budget->used.load() << "/"
                          << budget->max_total << " iterations used)\n";
            // A budget that ran out is a turn that ended for a reason the operator must be able to
            // find afterwards; on the deck it is silent by design (quiet_mode), so the file is the
            // only place it can live.
            core::logbook::emit(core::logbook::Level::Warn, "agent", "budget.exhausted",
                                {{"used", core::logbook::N(static_cast<double>(budget->used.load()))},
                                 {"max", core::logbook::N(static_cast<double>(budget->max_total))},
                                 {"depth", core::logbook::N(static_cast<double>(delegate_depth))}});
            break;
        }
        api_call_count += 1;

        // The window keeps itself inside the size a refusal taught it, before the wall instead
        // of after. With an engine the tape is the authority and the window is not sized.
        if (!context) window.keep_within();
        std::vector<core::Message> payload = window.payload();
        core::Json tools = core::json_arr();
        const bool kept = context && context->take_ephemeral(ephemeral_system_prompt);
        if (context) {
            payload = context->payload();
            tools = context->tools();
        } else if (registry) {
            for (auto& d : registry->get_definitions(registry->get_all_tool_names()))
                core::arr_push(tools, d);
        }
        if (!kept) attach_ephemeral(payload, ephemeral_system_prompt, context != nullptr, !system_prompt.empty());

        core::Message assistant;
        if (llm) {
            for (bool again = false;;) {   // refused for the window: rebuilt and sent once more
                try {
                    assistant = llm->chat(payload, tools);
                    break;
                } catch (const std::exception& e) {
                    if (again) throw;
                    if (context) {
                        // The engine cuts the epoch and the shorter payload goes back out.
                        if (!context->on_overflow(e.what())) throw;
                        again = true;
                        payload = context->payload();
                        tools = context->tools();
                        if (!kept) attach_ephemeral(payload, ephemeral_system_prompt, true, false);
                    } else {
                        // No engine: the window adjusts itself in place. The steps the transcript
                        // has moved past collapse to the line that names what they ran, and the
                        // shorter transcript goes back out. No epoch is written.
                        if (!window.on_refusal(e.what())) throw;
                        if (!window.adjust()) throw;
                        again = true;
                        payload = window.payload();
                        if (!kept) attach_ephemeral(payload, ephemeral_system_prompt, false, !system_prompt.empty());
                    }
                }
            }
        }
        if (assistant.role.empty()) assistant.role = "assistant";
        // a dropped duplicate leaves the message too, so no tool_call is ever recorded without its result
        assistant.tool_calls = cap_delegate_calls(dedup_tool_calls(assistant.tool_calls), 3);
        if (assistant.finish_reason.empty())
            assistant.finish_reason = assistant.has_tool_calls() ? "tool_calls" : "stop";

        // A reply that carries neither an answer nor a tool call did not end the turn. Thinking
        // alone is not an answer, and finish_reason=length says the answer was cut off mid-reply.
        // A blank message never reaches the tape -- it would sit there as an assistant turn with
        // nothing in it -- and the loop asks once more instead of ending on silence.
        const bool answered = assistant.has_tool_calls() || !assistant.content.empty();
        if (answered) {
            window.push(assistant);
            if (context) context->on_assistant(assistant);
            if (step_hook) step_hook(assistant);
        }

        if (!assistant.has_tool_calls()) {
            if (answered) {
                // finish_reason=length means the answer was cut off mid-sentence, not finished.
                // The partial reply is already on the tape, so the next call continues from it:
                // ending here would hand the operator a turn that stops in the middle of a word.
                // A cut-off reply is continued, whoever cut it: the token budget (finish
                // "length") or the wire dying mid-reply (finish "wire_cut", see
                // HttpLLM::chat's salvage). The partial is already on the tape, so the next
                // call continues from it.
                if (assistant.finish_reason == "length" || assistant.finish_reason == "wire_cut") {
                    ++cut_replies;
                    if (cut_replies <= kCutReplyContinuations && !is_cancelled())
                        continue;
                    const std::string by_what = assistant.finish_reason == "wire_cut"
                                                    ? "the wire dying mid-reply"
                                                    : "the token budget";
                    final_response = assistant.content +
                        "\n\n(The reply was cut off by " + by_what + " " + std::to_string(cut_replies) +
                        " time(s) and could not be continued, so the turn ends here.)";
                    break;
                }
                // The memory is owed to this turn. An engine that still has the recall for this question
                // in flight waits it out here -- the rest of the past-question budget -- and, when it
                // says something, appends it and asks once more: the draft is on the tape, the recall
                // under it, and the next reply is the answer. One hold per turn, never on an interrupt.
                if (context && !held_once && !is_cancelled() &&
                    api_call_count < max_iterations && budget->remaining() > 0 && context->before_final(assistant)) {
                    held_once = true;
                    continue;
                }
                final_response = assistant.content;
                break;
            }
            ++blank_replies;
            if (blank_replies <= kBlankReplyRetries && !is_cancelled())
                continue;
            const std::string cut = assistant.finish_reason == "length"
                                       ? " (the reply was cut off by the token budget)"
                                       : assistant.finish_reason == "wire_cut"
                                             ? " (the reply was cut off when the wire died mid-reply)"
                                             : "";
            final_response = std::string("The model answered this turn with nothing") + cut +
                             (assistant.reasoning.empty() ? " and no tool call" : " -- only thinking, no answer") +
                             ". It was retried " + std::to_string(blank_replies) +
                             " time(s) and stayed empty, so the turn ends here.";
            break;
        }

        const size_t before = window.size();
        execute_tool_calls(assistant, window, api_call_count);
        if (context) {
            const auto& items = window.payload();
            context->on_tool_results(std::vector<core::Message>(items.begin() + static_cast<long>(before), items.end()));
            context->after_tools();
        }

        // Mid-turn steering, after the round's results and the router's note: the
        // operator's newest words enter the next call, so a turn can be redirected
        // without waiting for it to finish.
        if (steer_hook && !is_cancelled()) {
            const std::vector<std::string> typed = steer_hook();
            if (!typed.empty()) {
                std::vector<core::Message> notes;
                for (const std::string& t : typed) {
                    core::Message m;
                    m.role = "user";
                    m.content = t;
                    notes.push_back(m);
                    window.push(std::move(m));
                }
                if (context) context->on_steering(notes);
            }
        }
    }

    if (final_response.empty() && !interrupted && !is_cancelled() &&
        max_iterations > 0 && api_call_count >= max_iterations)
        final_response = handle_max_iterations(window, api_call_count);
    return final_response;
}

}  // namespace agent
}  // namespace dd

