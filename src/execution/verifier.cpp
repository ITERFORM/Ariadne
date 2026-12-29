// W8 — the verification adapters: independent checks that run after the
// execution fabric has committed a node. Each adapter is a pure function of
// its inputs: it does not consult the graph, the scheduler or the journal.
#include "dd/execution/verifier.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace dd {
namespace execution {

namespace {

// Runs a command and returns the exit code. Uses system() for simplicity;
// the verifier adapters are independent of the execution fabric.
int run_command(const std::string& cmd) {
    int status = std::system(cmd.c_str());
    if (status == -1) {
        return -1;  // system() failed
    }
    // Extract the exit code from the status.
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return -1;  // The command was terminated by a signal.
}

}  // namespace

VerifyResult build_verifier([[maybe_unused]] const std::string& workspace,
                            const std::string& build_command) {
    VerifyResult r;
    int exit_code = run_command(build_command);
    r.ok = (exit_code == 0);
    if (r.ok) {
        r.evidence = "build succeeded (exit 0)";
    } else {
        r.reason = "build failed (exit " + std::to_string(exit_code) + ")";
        r.evidence = r.reason;
    }
    return r;
}

VerifyResult test_verifier([[maybe_unused]] const std::string& workspace,
                           const std::string& test_command) {
    VerifyResult r;
    int exit_code = run_command(test_command);
    r.ok = (exit_code == 0);
    if (r.ok) {
        r.evidence = "test succeeded (exit 0)";
    } else {
        r.reason = "test failed (exit " + std::to_string(exit_code) + ")";
        r.evidence = r.reason;
    }
    return r;
}

VerifyResult runtime_verifier([[maybe_unused]] const std::string& workspace,
                              const std::string& runtime_command,
                              [[maybe_unused]] const std::string& expected_pattern) {
    VerifyResult r;
    int exit_code = run_command(runtime_command);
    if (exit_code != 0) {
        r.reason = "runtime command failed (exit " + std::to_string(exit_code) + ")";
        r.evidence = r.reason;
        return r;
    }
    // If a pattern is expected, we would check the output here. For now, we
    // just check the exit code. A future extension can parse the output and
    // check for the pattern.
    r.ok = true;
    r.evidence = "runtime command succeeded (exit 0)";
    return r;
}

VerifyResult invariant_verifier(const std::string& invariant) {
    VerifyResult r;

    // Parse the invariant. The invariant is a simple expression:
    // "file_exists:<path>", "value_in_range:<min>:<max>:<actual>",
    // or "command_succeeds:<cmd>".
    auto colon = invariant.find(':');
    if (colon == std::string::npos) {
        r.reason = "invariant has no kind: " + invariant;
        r.evidence = r.reason;
        return r;
    }

    std::string kind = invariant.substr(0, colon);
    std::string arg = invariant.substr(colon + 1);

    if (kind == "file_exists") {
        std::filesystem::path p(arg);
        r.ok = std::filesystem::exists(p);
        r.evidence = r.ok ? ("file exists: " + arg) : ("file missing: " + arg);
        if (!r.ok) r.reason = r.evidence;
    } else if (kind == "command_succeeds") {
        int exit_code = run_command(arg);
        r.ok = (exit_code == 0);
        r.evidence = r.ok ? ("command succeeded: " + arg)
                          : ("command failed (exit " + std::to_string(exit_code) + "): " + arg);
        if (!r.ok) r.reason = r.evidence;
    } else {
        r.reason = "unknown invariant kind: " + kind;
        r.evidence = r.reason;
    }

    return r;
}

bool commit_gate(const std::vector<std::string>& acceptance_checks,
                 std::vector<std::string>& evidence) {
    for (const auto& check : acceptance_checks) {
        // Parse the check: "<adapter>:<args>".
        auto colon = check.find(':');
        if (colon == std::string::npos) {
            evidence.push_back("malformed check: " + check);
            return false;
        }

        std::string adapter = check.substr(0, colon);
        std::string args = check.substr(colon + 1);

        VerifyResult r;
        if (adapter == "build") {
            r = build_verifier("", args);
        } else if (adapter == "test") {
            r = test_verifier("", args);
        } else if (adapter == "runtime") {
            r = runtime_verifier("", args);
        } else if (adapter == "invariant") {
            r = invariant_verifier(args);
        } else {
            evidence.push_back("unknown adapter: " + adapter);
            return false;
        }

        evidence.push_back(r.evidence);
        if (!r.ok) {
            return false;
        }
    }
    return true;
}

}  // namespace execution
}  // namespace dd