#pragma once
// W9/W15 — real OS process isolation and unified supervised process launcher.
// Used by both ExecutionCoordinator and the W8/W14 verifier adapters so there
// is one audited process launch boundary. Reports the exact restrictions
// enforced by the kernel; when a profile requires isolation that the host
// cannot establish, execution fails closed (refused=true, spawned=false).
#include "dd/execution/journal.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace dd {
namespace execution {

// What level of OS isolation a command must run under.
enum class ExecutionProfile : std::uint8_t {
    Full,        // Unsandboxed supervised process (sandboxed is ALWAYS false)
    Restricted,  // Checked rlimits + no_new_privs + user/net namespaces + Landlock + seccomp-bpf
    Sandboxed,   // Full isolation: Restricted + mount namespace + sanitized credential-free env
};

const char* execution_profile_name(ExecutionProfile profile);

// Exact kernel restrictions verified in the child BEFORE exec.
struct SandboxEnforcement {
    bool rlimits_applied = false;
    bool no_new_privs = false;
    bool user_ns = false;
    bool net_ns = false;
    bool mount_ns = false;
    bool landlock = false;
    bool seccomp = false;
    bool env_sanitized = false;
    std::string failure_stage;  // non-empty when enforcement failed before exec
    int failure_errno = 0;
};

struct SandboxOptions {
    long timeout_ms = 60000;                // <= 0 disables wall timeout
    std::size_t max_output_bytes = 64u << 10;
    const std::atomic<bool>* cancel = nullptr;
    const std::atomic<bool>* cancel2 = nullptr;
    const std::atomic<bool>* cancel3 = nullptr;
    std::vector<std::string> extra_rw_paths;  // extra writable dirs under Landlock
    std::vector<std::string> extra_ro_paths;  // extra readable dirs under Landlock
    // When true (default), inability to enforce ANY restriction required by
    // Restricted or Sandboxed refuses execution before exec (fail closed).
    bool fail_closed = true;
    // Fault-injection hook for tests: names a primitive to treat as
    // unavailable ("rlimits", "no_new_privs", "user_ns", "net_ns", "mount_ns",
    // "landlock", "seccomp"). Empty in production.
    std::string inject_unavailable;
    // Optional correlation fields for ProcessStarted journal record.
    std::string task_id;
    std::string node_id;
    std::string graph_revision;
};

// The result of running a command through the supervised launcher.
struct SandboxResult {
    bool ok = false;
    bool spawned = false;           // true only if exec succeeded
    bool refused = false;           // true when required isolation could not be enforced
    bool timed_out = false;
    bool cancelled = false;
    int exit_code = -1;
    std::string output;             // bounded captured stdout+stderr
    bool output_truncated = false;
    std::string error;
    ExecutionProfile profile = ExecutionProfile::Full;
    // True ONLY when every restriction required by `profile` was actually
    // enforced by the kernel before exec. Always false for Full or on refusal.
    bool sandboxed = false;
    SandboxEnforcement enforced;
};

// Probes which isolation primitives the running host kernel permits right now
// (inside a disposable forked child so the caller process is untouched).
struct HostIsolationCaps {
    bool rlimits = false;
    bool no_new_privs = false;
    bool user_net_ns = false;
    bool mount_ns = false;
    bool landlock = false;
    bool seccomp = false;
    int landlock_abi = 0;
    bool supports(ExecutionProfile p) const {
        if (p == ExecutionProfile::Full) return true;
        if (p == ExecutionProfile::Restricted)
            return rlimits && no_new_privs && user_net_ns && landlock && seccomp;
        return rlimits && no_new_privs && user_net_ns && mount_ns && landlock && seccomp;
    }
};

HostIsolationCaps probe_host_isolation();

// Supervised process launcher with full options.
SandboxResult run_sandboxed(const std::string& workspace,
                            const std::string& cmd,
                            ExecutionProfile profile,
                            const SandboxOptions& opt,
                            Journal* journal = nullptr);

// Convenience overload with default SandboxOptions.
SandboxResult run_sandboxed(const std::string& workspace,
                            const std::string& cmd,
                            ExecutionProfile profile,
                            Journal* journal = nullptr);

// Checks /proc/self/status for active NoNewPrivs + Seccomp filter mode.
bool is_sandboxed();

// Checked resource-limit enforcement (clamped to current hard limits so
// lowering limits never fails with EPERM). Returns true only if every limit
// succeeded; sets err_out on failure.
bool set_resource_limits(ExecutionProfile profile, int* err_out = nullptr);

// Attempts to isolate the current process's network via user+network namespace.
// Returns true only when unshare actually succeeded; sets err_out on failure.
bool block_network(int* err_out = nullptr);

}  // namespace execution
}  // namespace dd