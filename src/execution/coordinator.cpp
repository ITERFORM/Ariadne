// W7 — the execution coordinator. Adapt a tool-call batch into a validated
// graph, run it through the Scheduler, and map the results back to the call
// order. When the fabric is disabled, a tool is unclassified, or the batch
// cannot be validated, the coordinator declines and the legacy path runs.
#include "dd/execution/coordinator.hpp"

#include "dd/core/json.hpp"
#include "dd/core/logbook.hpp"
#include "dd/execution/artifact.hpp"
#include "dd/execution/journal.hpp"
#include "dd/execution/scheduler.hpp"
#include "dd/execution/validate.hpp"
#include "dd/tools/contract.hpp"
#include "dd/tools/registry.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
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

std::atomic<std::uint64_t> g_task_counter{0};

}  // anon

ExecutionCoordinator::ExecutionCoordinator(tools::ToolRegistry* registry, CoordinatorOptions opt)
    : registry_(registry), opt_(std::move(opt)) {}

std::optional<ExecutionGraph> ExecutionCoordinator::build_graph(
    const std::vector<core::ToolCall>& calls, std::string& decline_reason) {
    ExecutionGraph g;

    // Task identity. W10: the id must be unique across processes too — the
    // journal directory is keyed by it, and two agents sharing a journal root
    // would otherwise write into the same directory (single-writer rule).
    const auto seq = g_task_counter.fetch_add(1, std::memory_order_relaxed);
    g.task.id = "fabric-" + std::to_string(static_cast<long>(::getpid())) + "-" +
                std::to_string(seq);
    g.task.workspace = opt_.workspace;
    g.task.requested_outcome = "execute tool batch";
    g.task.acceptance_criteria = {"all calls returned a result"};
    g.task.budget.wall_ms = 60000;
    g.task.budget.max_output_bytes = 64 * 1024 * 1024;
    g.task.budget.max_parallel = opt_.max_parallel;
    g.task.budget.max_retries = 0;

    // Determine the required capabilities and add grants.
    std::set<std::string> caps;
    for (const auto& call : calls) {
        const auto contract = registry_->contract_of(call.name);
        if (!contract.supervised_ok()) {
            decline_reason = "tool '" + call.name + "' has no classified contract";
            return std::nullopt;
        }
        const auto required = required_capabilities_for(contract.effect);
        for (const auto& cap : required) caps.insert(cap);
    }

    // Add grants for each unique capability. The coordinator is the issuer:
    // it grants the capabilities the batch needs, scoped to the workspace.
    for (const auto& cap : caps) {
        CapabilityGrant grant;
        grant.capability = cap;
        grant.resource_scope = opt_.workspace;
        grant.issuer = "coordinator";
        g.task.grants.push_back(grant);
    }

    // Create nodes. Each node is independent: the validator will reject the
    // graph if there are scope conflicts, and the coordinator will decline.
    for (size_t i = 0; i < calls.size(); ++i) {
        NodeSpec node;
        node.id = "n" + std::to_string(i);
        node.operation.tool = calls[i].name;
        bool repaired = false;
        node.operation.arguments = core::json_parse_args(calls[i].arguments, repaired);
        node.acceptance_checks = {"result observed"};
        g.nodes.push_back(node);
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

    // Build the graph.
    std::string decline_reason;
    auto graph = build_graph(calls, decline_reason);
    if (!graph) {
        result.decline_reason = decline_reason;
        return result;
    }

    // Validate the graph.
    Acceptance acc = accept_graph(*graph, *registry_, now_ns());
    if (!acc.ok) {
        result.decline_reason = "validation failed: " + acc.violations[0].message;
        return result;
    }

    // W10: the accepted graph carries the revision the journal records; when
    // the graph arrived without one, the acceptance digest is the revision.
    ValidatedGraph vg = *acc.graph;
    if (vg.graph.revision.empty()) vg.graph.revision = vg.digest;

    // W10: open the durable trace. The journal is single-writer, so every
    // fabric task gets its own directory under journal_dir. A journal that
    // cannot be opened declines the batch: the legacy path still runs the
    // calls, and the decline reason says why nothing was journaled.
    std::unique_ptr<Journal> journal;
    Journal* journal_ptr = nullptr;
    if (!opt_.journal_dir.empty()) {
        const std::filesystem::path jdir =
            std::filesystem::path(opt_.journal_dir) / vg.graph.task.id;
        std::string err;
        journal = Journal::open(jdir, {}, &err);
        if (!journal) {
            result.decline_reason = "execution journal could not be opened: " + err;
            return result;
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

    OperationExecutor exec = [this, &store, &vg](const OperationSpec& op) -> OperationOutcome {
        OperationOutcome out;
        std::string raw = registry_->dispatch(op.tool, op.arguments);
        // Parse the result into a Json.
        bool parsed = true;
        try {
            out.result = core::json_parse_strict(raw);
            out.ok = true;
        } catch (...) {
            // The result is not valid JSON. Wrap it.
            parsed = false;
            out.result = core::json_obj();
            core::obj_set(out.result, "__raw__", core::json_str(raw));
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

    // Map the results back to the call order.
    const auto& sched_results = sched.results();
    result.results.resize(calls.size());
    for (size_t i = 0; i < calls.size(); ++i) {
        if (i < sched_results.size() && sched_results[i].type == core::Json::Obj) {
            // Check if there's a __raw__ field.
            if (const auto* raw = core::json_get(sched_results[i], "__raw__"); raw && raw->type == core::Json::Str) {
                result.results[i] = raw->str;
            } else {
                result.results[i] = core::json_dump(sched_results[i]);
            }
        } else {
            // The node was cancelled or failed. Produce an error result.
            result.results[i] = "{\"error\":\"node did not complete\"}";
        }
    }

    result.handled = true;
    return result;
}

}  // namespace execution
}  // namespace dd