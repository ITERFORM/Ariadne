#pragma once
// W8 — the verification adapters: independent checks that run after the
// execution fabric has committed a node. Each adapter is a pure function of
// its inputs: it does not consult the graph, the scheduler or the journal.
// The scheduler calls the adapters after a node reaches Verifying; the result
// decides whether the node moves to Verified or Failed.
#include "dd/execution/graph.hpp"

#include <string>
#include <vector>

namespace dd {
namespace execution {

// The result of a verification check. A check either passes or fails; there
// is no partial pass. The evidence is the raw output the verifier produced
// (stdout, stderr, exit code, or the invariant's reason).
struct VerifyResult {
    bool ok = false;
    std::string evidence;   // what the verifier observed
    std::string reason;     // why it failed (empty when ok)
};

// ---- the four verifier adapters ----

// build_verifier: runs a build command and checks if it succeeded.
// The command is run in the workspace; the verifier checks the exit code.
VerifyResult build_verifier(const std::string& workspace,
                            const std::string& build_command);

// test_verifier: runs a test command and checks if it succeeded.
// The command is run in the workspace; the verifier checks the exit code.
VerifyResult test_verifier(const std::string& workspace,
                           const std::string& test_command);

// runtime_verifier: runs a runtime command and checks if it succeeded.
// The command is run in the workspace; the verifier checks the exit code
// and optionally checks the output for a pattern.
VerifyResult runtime_verifier(const std::string& workspace,
                              const std::string& runtime_command,
                              const std::string& expected_pattern = "");

// invariant_verifier: checks an invariant. The invariant is a predicate
// that must hold after the task completes. The verifier checks the predicate
// and returns the result.
//
// The predicate is a simple expression: "file_exists:<path>", "value_in_range:<min>:<max>:<actual>",
// or "command_succeeds:<cmd>". The verifier evaluates the predicate and returns the result.
VerifyResult invariant_verifier(const std::string& invariant);

// ---- the commit gate ----

// The commit gate: a task cannot become SUCCEEDED without passing acceptance
// evidence. The gate runs the acceptance checks and returns true only when all
// checks pass. Each check is a string that names a verifier adapter and its
// arguments (e.g., "build:make test", "test:ctest", "runtime:./run.sh",
// "invariant:file_exists:/tmp/result").
//
// The gate runs the adapters in order and returns true only when all adapters
// pass. The evidence vector collects the evidence from each adapter.
bool commit_gate(const std::vector<std::string>& acceptance_checks,
                 std::vector<std::string>& evidence);

}  // namespace execution
}  // namespace dd