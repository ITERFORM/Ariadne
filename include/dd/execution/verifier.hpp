#pragma once
// W8/W14 — independent verification adapters and commit gate. Each adapter is
// a deterministic, pure-input check run outside the planner: command adapters
// execute inside `workspace` with captured bounded output and a wall timeout,
// never via raw std::system(). The scheduler runs commit_gate() before any
// node may move from Verifying to Verified/Committed.
#include "dd/core/json.hpp"
#include "dd/execution/graph.hpp"
#include "dd/execution/sandbox.hpp"

#include <utility>
#include <string>
#include <vector>

namespace dd {
namespace execution {

// The result of a verification check. A check either passes or fails; there
// is no partial pass. The evidence is the observed verifier output (exit code,
// bounded stdout/stderr excerpt, or predicate observation).
struct VerifyResult {
    bool ok = false;
    std::string evidence;   // what the verifier observed
    std::string reason;     // why it failed (empty when ok)
};

// Inspect a tool's JSON payload for structured tool-level errors. Returns true
// (and fills `why`) when the payload reports a tool error:
//   - {"error": "<non-empty string>"}
//   - {"ok": false}
//   - {"isError": true}
//   - {"exit": <non-zero number>}
bool tool_result_has_error(const core::Json& payload, std::string* why = nullptr);

// ---- the verifier adapters ----

// build_verifier: runs a build command in `workspace`, captures bounded
// stdout/stderr, and checks exit code == 0.
VerifyResult build_verifier(const std::string& workspace,
                            const std::string& build_command,
                            ExecutionProfile profile = ExecutionProfile::Full);

// test_verifier: runs a test command in `workspace`, captures bounded
// stdout/stderr, and checks exit code == 0.
VerifyResult test_verifier(const std::string& workspace,
                           const std::string& test_command,
                            ExecutionProfile profile = ExecutionProfile::Full);

// runtime_verifier: runs a runtime command in `workspace`, captures bounded
// stdout/stderr, checks exit code == 0, and — when expected_pattern is
// non-empty — requires captured output to contain expected_pattern.
VerifyResult runtime_verifier(const std::string& workspace,
                              const std::string& runtime_command,
                              const std::string& expected_pattern = "",
                              ExecutionProfile profile = ExecutionProfile::Full);

// invariant_verifier: evaluates a concrete postcondition predicate:
//   - "file_exists:<path>" (relative paths resolve against workspace)
//   - "file_contains:<path>||<needle>"
//   - "value_in_range:<min>:<max>:<actual>"
//   - "command_succeeds:<cmd>" (runs in workspace with captured output)
VerifyResult invariant_verifier(const std::string& invariant,
                                const std::string& workspace = "",
                                ExecutionProfile profile = ExecutionProfile::Full);

// result_verifier: verifies structured tool result predicates:
//   - "ok" (tool result exists and carries no error/ok=false/isError/non-zero exit)
//   - "has:<key>" (tool result object has field <key>)
//   - "equals:<key>:<value>" (tool result field equals <value>)
VerifyResult result_verifier(const std::string& predicate,
                             const core::Json* tool_result);

// ---- the commit gate ----

// Runs every acceptance check in order against `workspace` and optional
// `tool_result`, collecting per-check evidence lines. Returns true only when
// all checks pass. Supported check formats:
//   - "build:<cmd>"
//   - "test:<cmd>"
//   - "runtime:<cmd>" or "runtime:<cmd>||<expected_pattern>"
//   - "invariant:<expr>"
//   - "result:<expr>"
// Any malformed check or unknown adapter fails closed.
bool commit_gate(const std::vector<std::string>& acceptance_checks,
                std::vector<std::string>& evidence,
                const std::string& workspace = "",
                const core::Json* tool_result = nullptr,
                ExecutionProfile profile = ExecutionProfile::Full,
                bool proposal_checks = false);

// ---- task-level acceptance criteria (W17 Phase 2) ----

// A parsed task-level acceptance criterion. Task criteria are shell-free by
// construction: they are predicates over the journaled node commitment and the
// workspace, never model-generated commands. Build/test/runtime commands are
// regular authorized execution nodes, not task verifiers (masterplan
// constraint: no arbitrary shell as an unverified task verifier).
struct TaskCriterion {
    enum class Kind { AllCommitted, NodeResult, Invariant };
    Kind kind = Kind::AllCommitted;
    std::string node_id;    // NodeResult: the referenced node id
    std::string invariant;  // Invariant: the expression after "invariant:"
};

// Parses one task-level acceptance criterion. Returns false when the criterion
// is outside the shell-free grammar, so validation can reject it structurally
// instead of trusting the model. Grammar:
//   "task:all_committed"
//   "result:<node_id>:ok"
//   "invariant:file_exists:<path>"
//   "invariant:file_contains:<path>||<needle>"
// Anything else — build:/test:/runtime: commands, invariant:command_succeeds:,
// or free prose — is rejected.
bool parse_task_criterion(const std::string& criterion, TaskCriterion& out);

// The verdict for one task criterion: a boolean plus the evidence line that
// justifies it. There is no partial pass.
struct TaskCriterionResult {
    bool ok = false;
    std::string evidence;
};

// Evaluates every task-level acceptance criterion against the final node
// commitment and the workspace. `node_commitment` pairs each node id with
// whether that node Committed. An unknown node id or an out-of-grammar
// criterion fails closed. This is the independent task verifier: the scheduler
// runs it in the Verifying walk, never inside a node executor.
std::vector<TaskCriterionResult> verify_task_criteria(
    const std::vector<std::string>& criteria,
    const std::vector<std::pair<std::string, bool>>& node_commitment,
    const std::string& workspace = "");

}  // namespace execution
}  // namespace dd