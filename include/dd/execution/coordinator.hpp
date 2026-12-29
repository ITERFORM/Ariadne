#pragma once
// W7 — the execution coordinator: the seam between the agent's tool-call batch
// and the execution fabric. The coordinator adapts a batch of tool calls into a
// validated graph, runs it through the Scheduler, and maps the results back to
// the call order. When the fabric is disabled, a tool is unclassified, or the
// batch cannot be validated, the coordinator declines and the legacy path runs.
//
// The coordinator is the single dispatch boundary: TUI, headless and delegate
// children all go through it. No double-dispatch: a call is either run by the
// fabric or by the legacy path, never both.
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "dd/core/json.hpp"
#include "dd/core/message.hpp"
#include "dd/execution/graph.hpp"
#include "dd/execution/scheduler.hpp"
#include "dd/execution/validate.hpp"
#include "dd/tools/contract.hpp"
#include "dd/tools/registry.hpp"

namespace dd {
namespace execution {

struct CoordinatorOptions {
    // The feature flag. When false, the coordinator declines and the legacy
    // path runs. This is the rollback lever during rollout.
    bool enabled = false;
    // The concurrency cap for the Scheduler. 1 means strictly serial.
    std::uint32_t max_parallel = 1;
    // The workspace the task runs in.
    std::string workspace;
    // W10: the durable trace. When journal_dir is set, every fabric task gets
    // its own journal directory under it (<journal_dir>/<task id>/) — the
    // journal is single-writer, and two tasks never share a writer. When
    // artifact_dir is set, results above artifact_threshold_bytes are stored
    // content-addressed and the journal carries the hash reference. Both
    // empty: the fabric runs without persisting (the pre-W10 behaviour).
    std::string journal_dir;
    std::string artifact_dir;
    std::uint64_t artifact_threshold_bytes = 256u << 10;
    // W10: bounded resource-aware scheduling passed through to the Scheduler.
    // May only clamp max_parallel down; see ResourceGate.
    ResourceGate gate;
};

struct CoordinationResult {
    // True when the fabric handled the batch. False when it declined and the
    // legacy path should run.
    bool handled = false;
    // The reason the fabric declined (empty when handled).
    std::string decline_reason;
    // One result per tool call, in call order. Only meaningful when handled.
    std::vector<std::string> results;
};

// The execution coordinator. Adapt a batch of tool calls into a validated
// graph, run it through the Scheduler, and map the results back to the call
// order. When the fabric is disabled, a tool is unclassified, or the batch
// cannot be validated, the coordinator declines and the legacy path runs.
class ExecutionCoordinator {
public:
    explicit ExecutionCoordinator(tools::ToolRegistry* registry, CoordinatorOptions opt);

    // Adapt a batch of tool calls into a validated graph, run it through the
    // Scheduler, and map the results back to the call order. Returns
    // handled=false when the fabric declined.
    CoordinationResult run(const std::vector<core::ToolCall>& calls);

private:
    // Build a graph from a batch of tool calls. Returns nullopt when any tool
    // is unclassified. The decline_reason is set when the graph cannot be built.
    std::optional<ExecutionGraph> build_graph(const std::vector<core::ToolCall>& calls,
                                                std::string& decline_reason);

    tools::ToolRegistry* registry_;
    CoordinatorOptions opt_;
};

}  // namespace execution
}  // namespace dd