#pragma once
// W9 — OS isolation and capability enforcement. The sandbox module provides
// restricted execution profiles that control what commands can be run, sets
// resource limits, and tracks sandbox state in the journal.
#include "dd/execution/journal.hpp"

#include <string>
#include <vector>

namespace dd {
namespace execution {

// The execution profile: what level of isolation a command runs under.
enum class ExecutionProfile {
    Full,        // No restrictions (the default for trusted commands).
    Restricted,  // Resource limits, no network, no child processes.
    Sandboxed,   // Full isolation: namespaces, seccomp, resource limits.
};

// The result of running a command under a profile.
struct SandboxResult {
    bool ok = false;
    int exit_code = -1;
    std::string output;
    std::string error;
    ExecutionProfile profile = ExecutionProfile::Full;
    bool sandboxed = false;  // True when the command ran in a sandbox.
};

// Runs a command under the given profile. The profile controls what resource
// limits are set, whether network access is allowed, and whether child
// processes are allowed.
//
// The workspace is the working directory for the command. The journal (if
// non-null) is used to record the sandbox state.
SandboxResult run_sandboxed(const std::string& workspace,
                            const std::string& cmd,
                            ExecutionProfile profile,
                            Journal* journal = nullptr);

// Checks whether the current process is running in a sandbox. Returns true
// when the process is running under a restricted profile (e.g., when it was
// started by run_sandboxed with a Restricted or Sandboxed profile).
bool is_sandboxed();

// Sets the resource limits for the current process. This is called by
// run_sandboxed before executing the command. The limits are:
// - RLIMIT_AS: maximum address space (memory)
// - RLIMIT_CPU: maximum CPU time
// - RLIMIT_NPROC: maximum number of processes
// - RLIMIT_NOFILE: maximum number of open files
void set_resource_limits(ExecutionProfile profile);

// Blocks network access for the current process. This is called by
// run_sandboxed when the profile is Restricted or Sandboxed.
void block_network();

}  // namespace execution
}  // namespace dd