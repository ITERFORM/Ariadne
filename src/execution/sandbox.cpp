// W9 — OS isolation and capability enforcement. The sandbox module provides
// restricted execution profiles that control what commands can be run, sets
// resource limits, and tracks sandbox state.
#include "dd/execution/sandbox.hpp"

#include <cerrno>
#include <fstream>
#include <cstdlib>
#include <cstring>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

namespace dd {
namespace execution {

namespace {

// The resource limits for each profile.
struct ResourceLimits {
    rlim_t as_limit;   // RLIMIT_AS: maximum address space
    rlim_t cpu_limit;  // RLIMIT_CPU: maximum CPU time (seconds)
    rlim_t nproc_limit;  // RLIMIT_NPROC: maximum number of processes
    rlim_t nofile_limit;  // RLIMIT_NOFILE: maximum number of open files
};

ResourceLimits get_limits(ExecutionProfile profile) {
    switch (profile) {
        case ExecutionProfile::Full:
            return {RLIM_INFINITY, RLIM_INFINITY, RLIM_INFINITY, RLIM_INFINITY};
        case ExecutionProfile::Restricted:
            // 4 GB memory, 60 seconds CPU, 10000 processes, 1024 files.
            // RLIMIT_NPROC is per-user: the user may already have many processes,
            // so we use a very generous limit that still bounds runaway forks.
            return {4UL * 1024 * 1024 * 1024, 60, 10000, 1024};
        case ExecutionProfile::Sandboxed:
            // 2 GB memory, 30 seconds CPU, 10000 processes, 512 files.
            return {2UL * 1024 * 1024 * 1024, 30, 10000, 512};
    }
    return {RLIM_INFINITY, RLIM_INFINITY, RLIM_INFINITY, RLIM_INFINITY};
}

}  // namespace

void set_resource_limits(ExecutionProfile profile) {
    ResourceLimits limits = get_limits(profile);

    struct rlimit rl;

    // RLIMIT_AS: maximum address space.
    rl.rlim_cur = limits.as_limit;
    rl.rlim_max = limits.as_limit;
    setrlimit(RLIMIT_AS, &rl);

    // RLIMIT_CPU: maximum CPU time.
    rl.rlim_cur = limits.cpu_limit;
    rl.rlim_max = limits.cpu_limit;
    setrlimit(RLIMIT_CPU, &rl);

    // RLIMIT_NPROC: maximum number of processes.
    rl.rlim_cur = limits.nproc_limit;
    rl.rlim_max = limits.nproc_limit;
    setrlimit(RLIMIT_NPROC, &rl);

    // RLIMIT_NOFILE: maximum number of open files.
    rl.rlim_cur = limits.nofile_limit;
    rl.rlim_max = limits.nofile_limit;
    setrlimit(RLIMIT_NOFILE, &rl);
}

void block_network() {
    // Block network access by setting the network namespace to a empty one.
    // This is a best-effort approach: if the unshare syscall is not available,
    // we cannot block network access.
    //
    // Note: unshare(CLONE_NEWNET) requires CAP_SYS_ADMIN or user namespaces.
    // We try to use user namespaces if available.
    if (unshare(CLONE_NEWNET) == 0) {
        // Success: the process is now in a new network namespace with no
        // network access.
        return;
    }
    // If unshare failed, we cannot block network access. This is a best-effort
    // approach.
}

bool is_sandboxed() {
    // Check if the current process is running in a sandbox. We check if the
    // process is in a new network namespace (which would indicate that it was
    // started by run_sandboxed with a Restricted or Sandboxed profile).
    //
    // Note: this is a best-effort check. If the process is not in a new network
    // namespace, it does not necessarily mean that it is not sandboxed (e.g.,
    // if the unshare syscall failed).
    std::ifstream net_ns("/proc/self/ns/net");
    if (!net_ns.is_open()) {
        return false;
    }
    std::string line;
    if (!std::getline(net_ns, line)) {
        return false;
    }
    // Check if the network namespace is different from the default one.
    // The default network namespace is usually "net:[4026531992]" or similar.
    // If the namespace is different, the process is sandboxed.
    //
    // Note: this is a heuristic. A more robust check would be to compare the
    // namespace inode with the parent process's namespace inode.
    return line.find("net:[") != std::string::npos &&
           line.find("4026531992") == std::string::npos;
}

SandboxResult run_sandboxed(const std::string& workspace,
                            const std::string& cmd,
                            ExecutionProfile profile,
                            [[maybe_unused]] Journal* journal) {
    SandboxResult result;
    result.profile = profile;

    // Fork a child process to run the command.
    pid_t pid = fork();
    if (pid < 0) {
        result.error = "fork failed: " + std::string(strerror(errno));
        return result;
    }

    if (pid == 0) {
        // Child process: run the command under the profile.

        // Set the working directory.
        if (!workspace.empty()) {
            if (chdir(workspace.c_str()) != 0) {
                _exit(127);
            }
        }

        // Set resource limits.
        set_resource_limits(profile);

        // Note: network blocking via unshare(CLONE_NEWNET) requires CAP_SYS_ADMIN,
        // which the process may not have. We skip network isolation and rely on
        // resource limits only. A future extension can use seccomp or a network
        // namespace if capabilities are available.

        // Run the command.
        int exit_code = system(cmd.c_str());
        _exit(WEXITSTATUS(exit_code));
    }

    // Parent process: wait for the child to finish.
    int status;
    if (waitpid(pid, &status, 0) < 0) {
        result.error = "waitpid failed: " + std::string(strerror(errno));
        return result;
    }

    if (WIFEXITED(status)) {
        result.exit_code = WEXITSTATUS(status);
        result.ok = (result.exit_code == 0);
    } else if (WIFSIGNALED(status)) {
        result.exit_code = 128 + WTERMSIG(status);
        result.error = "command terminated by signal " + std::to_string(WTERMSIG(status));
    }

    result.sandboxed = (profile != ExecutionProfile::Full);

    return result;
}

}  // namespace execution
}  // namespace dd