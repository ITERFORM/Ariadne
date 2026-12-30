// W9/W15 — real Linux OS process isolation and unified supervised launcher.
// Uses checked rlimits, user+network+mount namespaces, Landlock filesystem
// confinement, seccomp-bpf syscall filtering, sanitized environments, bounded
// pipe output capture, wall timeouts, and fail-closed enforcement reporting.
#include "dd/execution/sandbox.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/landlock.h>
#include <linux/seccomp.h>
#include <poll.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace dd {
namespace execution {

const char* execution_profile_name(ExecutionProfile profile) {
    switch (profile) {
        case ExecutionProfile::Full: return "full";
        case ExecutionProfile::Restricted: return "restricted";
        case ExecutionProfile::Sandboxed: return "sandboxed";
    }
    return "unknown";
}

namespace {

struct ResourceLimits {
    rlim_t as_limit;      // RLIMIT_AS: address space
    rlim_t cpu_limit;     // RLIMIT_CPU: CPU seconds
    rlim_t nofile_limit;  // RLIMIT_NOFILE: open fds
    rlim_t fsize_limit;   // RLIMIT_FSIZE: max single file write
    rlim_t core_limit;    // RLIMIT_CORE: core dump size
};

ResourceLimits get_limits(ExecutionProfile profile) {
    switch (profile) {
        case ExecutionProfile::Full:
            return {RLIM_INFINITY, RLIM_INFINITY, RLIM_INFINITY, RLIM_INFINITY, RLIM_INFINITY};
        case ExecutionProfile::Restricted:
            return {4ULL * 1024 * 1024 * 1024, 60, 512, 512ULL * 1024 * 1024, 0};
        case ExecutionProfile::Sandboxed:
            return {2ULL * 1024 * 1024 * 1024, 30, 256, 256ULL * 1024 * 1024, 0};
    }
    return {RLIM_INFINITY, RLIM_INFINITY, RLIM_INFINITY, RLIM_INFINITY, RLIM_INFINITY};
}

// Clamp a resource limit downward only — never try to raise rlim_max above
// the current hard limit (which returns EPERM for unprivileged processes).
bool clamp_rlimit(int resource, rlim_t want, int& err_out) {
    if (want == RLIM_INFINITY) return true;
    struct rlimit cur {};
    if (::getrlimit(resource, &cur) != 0) {
        err_out = errno;
        return false;
    }
    struct rlimit next {};
    next.rlim_max = (cur.rlim_max == RLIM_INFINITY) ? want : std::min(want, cur.rlim_max);
    next.rlim_cur = (cur.rlim_cur == RLIM_INFINITY) ? next.rlim_max
                                                    : std::min(next.rlim_max, cur.rlim_cur);
    if (next.rlim_cur > want) next.rlim_cur = want;
    if (::setrlimit(resource, &next) != 0) {
        err_out = errno;
        return false;
    }
    return true;
}

// Async-signal-safe helper to write a small string into a /proc file inside
// the post-fork child (no heap allocation).
bool write_proc_str(const char* path, const char* data, std::size_t len, int& err_out) {
    const int fd = ::open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        err_out = errno;
        return false;
    }
    const ssize_t w = ::write(fd, data, len);
    const int e = errno;
    ::close(fd);
    if (w != static_cast<ssize_t>(len)) {
        err_out = (w < 0) ? e : EIO;
        return false;
    }
    return true;
}

// Format "0 <id> 1\n" into stack buffer without stdio/malloc.
std::size_t format_id_map(char* buf, std::size_t cap, unsigned long id) {
    if (cap < 32) return 0;
    char digits[24];
    std::size_t nd = 0;
    if (id == 0) {
        digits[nd++] = '0';
    } else {
        while (id > 0 && nd < sizeof(digits)) {
            digits[nd++] = static_cast<char>('0' + (id % 10));
            id /= 10;
        }
    }
    std::size_t pos = 0;
    buf[pos++] = '0';
    buf[pos++] = ' ';
    for (std::size_t i = nd; i > 0; --i) buf[pos++] = digits[i - 1];
    buf[pos++] = ' ';
    buf[pos++] = '1';
    buf[pos++] = '\n';
    buf[pos] = '\0';
    return pos;
}

bool setup_user_uid_gid_maps(uid_t uid, gid_t gid, int& err_out) {
    // Must deny setgroups before writing gid_map as an unprivileged user.
    if (!write_proc_str("/proc/self/setgroups", "deny", 4, err_out)) {
        // ENOENT on older/non-setgroups kernels is tolerable; EPERM/EACCES is not.
        if (err_out != ENOENT) return false;
    }
    char ubuf[64];
    const std::size_t ulen = format_id_map(ubuf, sizeof(ubuf), static_cast<unsigned long>(uid));
    if (!write_proc_str("/proc/self/uid_map", ubuf, ulen, err_out)) return false;

    char gbuf[64];
    const std::size_t glen = format_id_map(gbuf, sizeof(gbuf), static_cast<unsigned long>(gid));
    if (!write_proc_str("/proc/self/gid_map", gbuf, glen, err_out)) return false;
    return true;
}

// Install Landlock filesystem ruleset (async-signal-safe: uses only syscalls
// and pre-computed C-string arrays prepared in the parent before fork()).
bool apply_landlock(const char* const* ro_paths, std::size_t n_ro,
                    const char* const* rw_paths, std::size_t n_rw,
                    int& err_out, int* abi_out = nullptr) {
#if defined(SYS_landlock_create_ruleset) && defined(SYS_landlock_add_rule) && \
    defined(SYS_landlock_restrict_self)
    const long abi =
        ::syscall(SYS_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION);
    if (abi < 1) {
        err_out = (abi < 0) ? errno : ENOSYS;
        return false;
    }
    if (abi_out) *abi_out = static_cast<int>(abi);

    std::uint64_t fs_all =
        LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_WRITE_FILE |
        LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR |
        LANDLOCK_ACCESS_FS_REMOVE_DIR | LANDLOCK_ACCESS_FS_REMOVE_FILE |
        LANDLOCK_ACCESS_FS_MAKE_CHAR | LANDLOCK_ACCESS_FS_MAKE_DIR |
        LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_MAKE_SOCK |
        LANDLOCK_ACCESS_FS_MAKE_FIFO | LANDLOCK_ACCESS_FS_MAKE_BLOCK |
        LANDLOCK_ACCESS_FS_MAKE_SYM;
#ifdef LANDLOCK_ACCESS_FS_REFER
    if (abi >= 2) fs_all |= LANDLOCK_ACCESS_FS_REFER;
#endif
#ifdef LANDLOCK_ACCESS_FS_TRUNCATE
    if (abi >= 3) fs_all |= LANDLOCK_ACCESS_FS_TRUNCATE;
#endif

    const std::uint64_t fs_ro_dir =
        LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR;
    const std::uint64_t fs_ro_file = LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_READ_FILE;
    const std::uint64_t fs_rw_dir =
        fs_all & ~(LANDLOCK_ACCESS_FS_MAKE_CHAR | LANDLOCK_ACCESS_FS_MAKE_BLOCK);
    std::uint64_t fs_rw_file =
        LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_WRITE_FILE;
#ifdef LANDLOCK_ACCESS_FS_TRUNCATE
    if (abi >= 3) fs_rw_file |= LANDLOCK_ACCESS_FS_TRUNCATE;
#endif

    struct landlock_ruleset_attr attr {};
    attr.handled_access_fs = fs_all;
    const int ruleset_fd =
        static_cast<int>(::syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0));
    if (ruleset_fd < 0) {
        err_out = errno;
        return false;
    }

    auto add_path = [&](const char* path, bool writable) -> bool {
        if (!path || !*path) return true;
        const int fd = ::open(path, O_PATH | O_CLOEXEC);
        if (fd < 0) {
            // Standard system paths like /lib64 or /sbin may not exist on every distro.
            return true;
        }
        struct stat st {};
        const bool is_dir = (::fstat(fd, &st) == 0 && S_ISDIR(st.st_mode));
        struct landlock_path_beneath_attr pb {};
        pb.parent_fd = fd;
        pb.allowed_access = writable ? (is_dir ? fs_rw_dir : fs_rw_file)
                                     : (is_dir ? fs_ro_dir : fs_ro_file);
        const long rc =
            ::syscall(SYS_landlock_add_rule, ruleset_fd, LANDLOCK_RULE_PATH_BENEATH, &pb, 0);
        const int e = errno;
        ::close(fd);
        if (rc != 0) {
            err_out = e;
            return false;
        }
        return true;
    };

    for (std::size_t i = 0; i < n_ro; ++i) {
        if (!add_path(ro_paths[i], false)) {
            ::close(ruleset_fd);
            return false;
        }
    }
    for (std::size_t i = 0; i < n_rw; ++i) {
        if (!add_path(rw_paths[i], true)) {
            ::close(ruleset_fd);
            return false;
        }
    }

    if (::syscall(SYS_landlock_restrict_self, ruleset_fd, 0) != 0) {
        err_out = errno;
        ::close(ruleset_fd);
        return false;
    }
    ::close(ruleset_fd);
    return true;
#else
    (void)ro_paths;
    (void)n_ro;
    (void)rw_paths;
    (void)n_rw;
    (void)abi_out;
    err_out = ENOSYS;
    return false;
#endif
}

// Install seccomp-bpf filter denying dangerous host-escape syscalls and
// AF_INET/AF_INET6/AF_NETLINK/AF_PACKET socket creation (defense-in-depth on
// top of CLONE_NEWNET). Async-signal-safe: stack-only BPF program.
bool apply_seccomp_bpf(int& err_out) {
#if defined(__x86_64__) || defined(__aarch64__)
#if defined(__x86_64__)
    constexpr std::uint32_t kArch = AUDIT_ARCH_X86_64;
#else
    constexpr std::uint32_t kArch = AUDIT_ARCH_AARCH64;
#endif
    struct sock_filter prog[96];
    std::size_t n = 0;
    auto push = [&](std::uint16_t code, std::uint8_t jt, std::uint8_t jf, std::uint32_t k) {
        if (n < 96) prog[n++] = sock_filter{code, jt, jf, k};
    };

    // 1. Verify architecture — reject compat / wrong-arch syscall ABIs with EPERM.
    push(BPF_LD | BPF_W | BPF_ABS, 0, 0,
         static_cast<std::uint32_t>(offsetof(struct seccomp_data, arch)));
    push(BPF_JMP | BPF_JEQ | BPF_K, 1, 0, kArch);
    push(BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ERRNO | EPERM);

    // 2. Load syscall number.
    push(BPF_LD | BPF_W | BPF_ABS, 0, 0,
         static_cast<std::uint32_t>(offsetof(struct seccomp_data, nr)));

    auto deny_nr = [&](std::uint32_t nr) {
        push(BPF_JMP | BPF_JEQ | BPF_K, 0, 1, nr);
        push(BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ERRNO | EPERM);
    };

#ifdef __NR_ptrace
    deny_nr(__NR_ptrace);
#endif
#ifdef __NR_process_vm_readv
    deny_nr(__NR_process_vm_readv);
#endif
#ifdef __NR_process_vm_writev
    deny_nr(__NR_process_vm_writev);
#endif
#ifdef __NR_mount
    deny_nr(__NR_mount);
#endif
#ifdef __NR_umount2
    deny_nr(__NR_umount2);
#endif
#ifdef __NR_pivot_root
    deny_nr(__NR_pivot_root);
#endif
#ifdef __NR_chroot
    deny_nr(__NR_chroot);
#endif
#ifdef __NR_kexec_load
    deny_nr(__NR_kexec_load);
#endif
#ifdef __NR_kexec_file_load
    deny_nr(__NR_kexec_file_load);
#endif
#ifdef __NR_init_module
    deny_nr(__NR_init_module);
#endif
#ifdef __NR_finit_module
    deny_nr(__NR_finit_module);
#endif
#ifdef __NR_delete_module
    deny_nr(__NR_delete_module);
#endif
#ifdef __NR_reboot
    deny_nr(__NR_reboot);
#endif
#ifdef __NR_swapon
    deny_nr(__NR_swapon);
#endif
#ifdef __NR_swapoff
    deny_nr(__NR_swapoff);
#endif
#ifdef __NR_bpf
    deny_nr(__NR_bpf);
#endif
#ifdef __NR_perf_event_open
    deny_nr(__NR_perf_event_open);
#endif
#ifdef __NR_userfaultfd
    deny_nr(__NR_userfaultfd);
#endif
#ifdef __NR_io_uring_setup
    deny_nr(__NR_io_uring_setup);
#endif
#ifdef __NR_setns
    deny_nr(__NR_setns);
#endif
#ifdef __NR_unshare
    deny_nr(__NR_unshare);
#endif
#ifdef __NR_keyctl
    deny_nr(__NR_keyctl);
#endif
#ifdef __NR_add_key
    deny_nr(__NR_add_key);
#endif
#ifdef __NR_request_key
    deny_nr(__NR_request_key);
#endif

    // 3. Block network socket families (AF_INET, AF_INET6, AF_NETLINK, AF_PACKET).
#ifdef __NR_socket
    // If nr != __NR_socket -> jump over the 9 socket-domain instructions to ALLOW.
    push(BPF_JMP | BPF_JEQ | BPF_K, 0, 9, __NR_socket);
    push(BPF_LD | BPF_W | BPF_ABS, 0, 0,
         static_cast<std::uint32_t>(offsetof(struct seccomp_data, args[0])));
    push(BPF_JMP | BPF_JEQ | BPF_K, 0, 1, AF_INET);
    push(BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ERRNO | EPERM);
    push(BPF_JMP | BPF_JEQ | BPF_K, 0, 1, AF_INET6);
    push(BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ERRNO | EPERM);
    push(BPF_JMP | BPF_JEQ | BPF_K, 0, 1, AF_NETLINK);
    push(BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ERRNO | EPERM);
    push(BPF_JMP | BPF_JEQ | BPF_K, 0, 1, AF_PACKET);
    push(BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ERRNO | EPERM);
#endif

    // 4. Default allow.
    push(BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ALLOW);

    struct sock_fprog fprog {};
    fprog.len = static_cast<unsigned short>(n);
    fprog.filter = prog;

    if (::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &fprog) != 0) {
        err_out = errno;
        return false;
    }
    return true;
#else
    err_out = ENOSYS;
    return false;
#endif
}

// Binary pod passed over the child->parent status pipe before exec().
enum class StageCode : std::uint8_t {
    None = 0,
    Chdir,
    UserNs,
    NetNs,
    MountNs,
    Rlimits,
    NoNewPrivs,
    Landlock,
    Seccomp,
    Exec,
};

const char* stage_name(StageCode c) {
    switch (c) {
        case StageCode::None: return "";
        case StageCode::Chdir: return "chdir";
        case StageCode::UserNs: return "user_ns";
        case StageCode::NetNs: return "net_ns";
        case StageCode::MountNs: return "mount_ns";
        case StageCode::Rlimits: return "rlimits";
        case StageCode::NoNewPrivs: return "no_new_privs";
        case StageCode::Landlock: return "landlock";
        case StageCode::Seccomp: return "seccomp";
        case StageCode::Exec: return "exec";
    }
    return "unknown";
}

struct ChildReport {
    bool ok = false;
    bool rlimits_applied = false;
    bool no_new_privs = false;
    bool user_ns = false;
    bool net_ns = false;
    bool mount_ns = false;
    bool landlock = false;
    bool seccomp = false;
    bool env_sanitized = false;
    StageCode failed_stage = StageCode::None;
    int err = 0;
};

bool write_exact(int fd, const void* buf, std::size_t n) {
    const char* p = static_cast<const char*>(buf);
    while (n > 0) {
        const ssize_t w = ::write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        p += static_cast<std::size_t>(w);
        n -= static_cast<std::size_t>(w);
    }
    return true;
}

bool read_exact(int fd, void* buf, std::size_t n) {
    char* p = static_cast<char*>(buf);
    while (n > 0) {
        const ssize_t r = ::read(fd, p, n);
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (r == 0) return false;
        p += static_cast<std::size_t>(r);
        n -= static_cast<std::size_t>(r);
    }
    return true;
}

void journal_process_event(Journal* journal, const SandboxOptions& opt,
                           const SandboxResult& res, const std::string& cmd) {
    if (!journal || opt.task_id.empty()) return;
    JournalEvent ev;
    ev.task_id = opt.task_id;
    ev.node_id = opt.node_id;
    ev.graph_revision = opt.graph_revision;
    ev.timestamp_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    ev.type = EventType::ProcessStarted;
    core::Json p = core::json_obj();
    core::obj_set(p, "cmd", core::json_str(cmd.substr(0, 512)));
    core::obj_set(p, "profile", core::json_str(execution_profile_name(res.profile)));
    core::obj_set(p, "sandboxed", core::json_bool(res.sandboxed));
    core::obj_set(p, "spawned", core::json_bool(res.spawned));
    core::obj_set(p, "refused", core::json_bool(res.refused));
    core::Json enf = core::json_obj();
    core::obj_set(enf, "rlimits", core::json_bool(res.enforced.rlimits_applied));
    core::obj_set(enf, "no_new_privs", core::json_bool(res.enforced.no_new_privs));
    core::obj_set(enf, "user_ns", core::json_bool(res.enforced.user_ns));
    core::obj_set(enf, "net_ns", core::json_bool(res.enforced.net_ns));
    core::obj_set(enf, "mount_ns", core::json_bool(res.enforced.mount_ns));
    core::obj_set(enf, "landlock", core::json_bool(res.enforced.landlock));
    core::obj_set(enf, "seccomp", core::json_bool(res.enforced.seccomp));
    core::obj_set(enf, "env_sanitized", core::json_bool(res.enforced.env_sanitized));
    if (!res.enforced.failure_stage.empty()) {
        core::obj_set(enf, "failure_stage", core::json_str(res.enforced.failure_stage));
        core::obj_set(enf, "failure_errno",
                      core::json_num(static_cast<double>(res.enforced.failure_errno)));
    }
    core::obj_set(p, "enforced", enf);
    ev.payload = p;
    (void)journal->append_with(ev, Durability::Buffered);
}

}  // namespace

bool set_resource_limits(ExecutionProfile profile, int* err_out) {
    if (profile == ExecutionProfile::Full) return true;
    const ResourceLimits lim = get_limits(profile);
    int e = 0;
    if (!clamp_rlimit(RLIMIT_AS, lim.as_limit, e) ||
        !clamp_rlimit(RLIMIT_CPU, lim.cpu_limit, e) ||
        !clamp_rlimit(RLIMIT_NOFILE, lim.nofile_limit, e) ||
        !clamp_rlimit(RLIMIT_FSIZE, lim.fsize_limit, e) ||
        !clamp_rlimit(RLIMIT_CORE, lim.core_limit, e)) {
        if (err_out) *err_out = e;
        return false;
    }
    return true;
}

bool block_network(int* err_out) {
    const uid_t uid = ::geteuid();
    const gid_t gid = ::getegid();
    if (::unshare(CLONE_NEWUSER | CLONE_NEWNET) == 0) {
        int e = 0;
        if (!setup_user_uid_gid_maps(uid, gid, e)) {
            if (err_out) *err_out = e;
            return false;
        }
        return true;
    }
    const int e1 = errno;
    if (::unshare(CLONE_NEWNET) == 0) return true;
    if (err_out) *err_out = (errno != 0) ? errno : e1;
    return false;
}

bool is_sandboxed() {
    std::ifstream status("/proc/self/status");
    if (!status.is_open()) return false;
    bool nnp = false;
    bool seccomp_filter = false;
    std::string line;
    while (std::getline(status, line)) {
        if (line.rfind("NoNewPrivs:", 0) == 0) {
            nnp = line.find('1') != std::string::npos;
        } else if (line.rfind("Seccomp:", 0) == 0) {
            // 2 == SECCOMP_MODE_FILTER
            seccomp_filter = line.find('2') != std::string::npos;
        }
    }
    return nnp && seccomp_filter;
}

HostIsolationCaps probe_host_isolation() {
    HostIsolationCaps caps;
    int pfd[2];
    if (::pipe2(pfd, O_CLOEXEC) != 0) return caps;
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pfd[0]);
        ::close(pfd[1]);
        return caps;
    }
    if (pid == 0) {
        ::close(pfd[0]);
        HostIsolationCaps c;
        int e = 0;
        // 1. rlimits
        c.rlimits = set_resource_limits(ExecutionProfile::Sandboxed, &e);
        // 2. user + net + mount namespaces (probe in order)
        const uid_t uid = ::geteuid();
        const gid_t gid = ::getegid();
        if (::unshare(CLONE_NEWUSER | CLONE_NEWNET | CLONE_NEWNS) == 0) {
            if (setup_user_uid_gid_maps(uid, gid, e)) {
                c.user_net_ns = true;
                c.mount_ns = (::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) == 0);
            }
        } else if (::unshare(CLONE_NEWUSER | CLONE_NEWNET) == 0) {
            if (setup_user_uid_gid_maps(uid, gid, e)) c.user_net_ns = true;
        } else if (::unshare(CLONE_NEWNET) == 0) {
            c.user_net_ns = true;
        }
        // 3. no_new_privs
        c.no_new_privs = (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0);
        // 4. landlock (requires no_new_privs)
        if (c.no_new_privs) {
            const char* ro[] = {"/usr", "/lib", "/lib64", "/bin", "/etc"};
            const char* rw[] = {"/dev/null"};
            c.landlock = apply_landlock(ro, 5, rw, 1, e, &c.landlock_abi);
        }
        // 5. seccomp (requires no_new_privs)
        if (c.no_new_privs) {
            c.seccomp = apply_seccomp_bpf(e);
        }
        (void)write_exact(pfd[1], &c, sizeof(c));
        ::close(pfd[1]);
        ::_exit(0);
    }
    ::close(pfd[1]);
    (void)read_exact(pfd[0], &caps, sizeof(caps));
    ::close(pfd[0]);
    int st = 0;
    while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return caps;
}

SandboxResult run_sandboxed(const std::string& workspace,
                            const std::string& cmd,
                            ExecutionProfile profile,
                            const SandboxOptions& opt,
                            Journal* journal) {
    SandboxResult result;
    result.profile = profile;

    if (cmd.empty()) {
        result.error = "empty command";
        journal_process_event(journal, opt, result, cmd);
        return result;
    }

    // Validate workspace up front in the parent.
    std::string effective_ws = workspace;
    if (!effective_ws.empty()) {
        std::error_code ec;
        if (!std::filesystem::is_directory(effective_ws, ec)) {
            result.error = "workspace does not exist or is not a directory: " + effective_ws;
            journal_process_event(journal, opt, result, cmd);
            return result;
        }
    } else if (profile != ExecutionProfile::Full) {
        std::error_code ec;
        effective_ws = std::filesystem::current_path(ec).string();
    }

    // Pre-build all C-string arrays in the parent so the post-fork child does
    // ZERO dynamic allocation (async-signal-safe).
    std::vector<std::string> ro_storage = {
        "/usr", "/lib", "/lib64", "/bin", "/sbin", "/etc", "/proc",
        "/dev/null", "/dev/zero", "/dev/urandom",
    };
    for (const auto& p : opt.extra_ro_paths) {
        if (!p.empty()) ro_storage.push_back(p);
    }
    std::vector<const char*> ro_ptrs;
    ro_ptrs.reserve(ro_storage.size());
    for (const auto& s : ro_storage) ro_ptrs.push_back(s.c_str());

    std::vector<std::string> rw_storage;
    if (!effective_ws.empty()) rw_storage.push_back(effective_ws);
    rw_storage.push_back("/dev/null");
    for (const auto& p : opt.extra_rw_paths) {
        if (!p.empty()) rw_storage.push_back(p);
    }
    std::vector<const char*> rw_ptrs;
    rw_ptrs.reserve(rw_storage.size());
    for (const auto& s : rw_storage) rw_ptrs.push_back(s.c_str());

    // Sanitized minimal environment for Sandboxed profile (strips secrets).
    std::vector<std::string> clean_env_storage;
    std::vector<const char*> clean_env_ptrs;
    if (profile == ExecutionProfile::Sandboxed) {
        clean_env_storage.push_back("PATH=/usr/local/bin:/usr/bin:/bin");
        clean_env_storage.push_back("LC_ALL=C");
        clean_env_storage.push_back("LANG=C");
        if (!effective_ws.empty()) {
            clean_env_storage.push_back("HOME=" + effective_ws);
            clean_env_storage.push_back("TMPDIR=" + effective_ws);
        }
        for (const auto& s : clean_env_storage) clean_env_ptrs.push_back(s.c_str());
        clean_env_ptrs.push_back(nullptr);
    }

    // Parse optional fault injection in the parent.
    StageCode inject_stage = StageCode::None;
    if (opt.inject_unavailable == "rlimits") inject_stage = StageCode::Rlimits;
    else if (opt.inject_unavailable == "no_new_privs") inject_stage = StageCode::NoNewPrivs;
    else if (opt.inject_unavailable == "user_ns") inject_stage = StageCode::UserNs;
    else if (opt.inject_unavailable == "net_ns") inject_stage = StageCode::NetNs;
    else if (opt.inject_unavailable == "mount_ns") inject_stage = StageCode::MountNs;
    else if (opt.inject_unavailable == "landlock") inject_stage = StageCode::Landlock;
    else if (opt.inject_unavailable == "seccomp") inject_stage = StageCode::Seccomp;

    int out_pipe[2], status_pipe[2], exec_pipe[2];
    if (::pipe2(out_pipe, O_CLOEXEC) != 0) {
        result.error = std::string("pipe2 failed: ") + std::strerror(errno);
        journal_process_event(journal, opt, result, cmd);
        return result;
    }
    if (::pipe2(status_pipe, O_CLOEXEC) != 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        result.error = std::string("pipe2 failed: ") + std::strerror(errno);
        journal_process_event(journal, opt, result, cmd);
        return result;
    }
    if (::pipe2(exec_pipe, O_CLOEXEC) != 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(status_pipe[0]);
        ::close(status_pipe[1]);
        result.error = std::string("pipe2 failed: ") + std::strerror(errno);
        journal_process_event(journal, opt, result, cmd);
        return result;
    }

    const uid_t parent_uid = ::geteuid();
    const gid_t parent_gid = ::getegid();
    const char* ws_cstr = workspace.empty() ? nullptr : workspace.c_str();
    const char* cmd_cstr = cmd.c_str();

    const pid_t pid = ::fork();
    if (pid < 0) {
        const int e = errno;
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(status_pipe[0]);
        ::close(status_pipe[1]);
        ::close(exec_pipe[0]);
        ::close(exec_pipe[1]);
        result.error = std::string("fork failed: ") + std::strerror(e);
        journal_process_event(journal, opt, result, cmd);
        return result;
    }

    if (pid == 0) {
        // ---- child process (async-signal-safe only) ----
        ::close(out_pipe[0]);
        ::close(status_pipe[0]);
        ::close(exec_pipe[0]);
        (void)::setpgid(0, 0);

        ChildReport rep;
        auto abort_child = [&](StageCode stage, int e) {
            rep.ok = false;
            rep.failed_stage = stage;
            rep.err = e ? e : EPERM;
            (void)write_exact(status_pipe[1], &rep, sizeof(rep));
            ::close(status_pipe[1]);
            ::close(exec_pipe[1]);
            ::close(out_pipe[1]);
            ::_exit(126);
        };

        if (::dup2(out_pipe[1], STDOUT_FILENO) < 0 || ::dup2(out_pipe[1], STDERR_FILENO) < 0) {
            abort_child(StageCode::Exec, errno);
        }
        ::close(out_pipe[1]);

        const int devnull = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (devnull >= 0) {
            (void)::dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) ::close(devnull);
        }

        if (ws_cstr && ::chdir(ws_cstr) != 0) {
            abort_child(StageCode::Chdir, errno);
        }

        if (profile != ExecutionProfile::Full) {
            const bool need_mount_ns = (profile == ExecutionProfile::Sandboxed);
            int e = 0;

            // 1. Namespaces: user + network (+ mount for Sandboxed).
            if (inject_stage == StageCode::UserNs) abort_child(StageCode::UserNs, ENOSYS);
            if (inject_stage == StageCode::NetNs) abort_child(StageCode::NetNs, EPERM);
            if (need_mount_ns && inject_stage == StageCode::MountNs)
                abort_child(StageCode::MountNs, EPERM);

            const int ns_flags =
                CLONE_NEWUSER | CLONE_NEWNET | (need_mount_ns ? CLONE_NEWNS : 0);
            if (::unshare(ns_flags) == 0) {
                if (!setup_user_uid_gid_maps(parent_uid, parent_gid, e)) {
                    abort_child(StageCode::UserNs, e);
                }
                rep.user_ns = true;
                rep.net_ns = true;
                if (need_mount_ns) {
                    if (::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) {
                        abort_child(StageCode::MountNs, errno);
                    }
                    rep.mount_ns = true;
                }
            } else {
                const int unshare_err = errno;
                // Fallback only if process already has CAP_SYS_ADMIN without userns.
                const int priv_flags = CLONE_NEWNET | (need_mount_ns ? CLONE_NEWNS : 0);
                if (::unshare(priv_flags) == 0) {
                    rep.net_ns = true;
                    if (need_mount_ns) {
                        if (::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) {
                            abort_child(StageCode::MountNs, errno);
                        }
                        rep.mount_ns = true;
                    }
                } else {
                    abort_child(StageCode::UserNs, unshare_err);
                }
            }

            // 2. Checked resource limits.
            if (inject_stage == StageCode::Rlimits) abort_child(StageCode::Rlimits, EPERM);
            if (!set_resource_limits(profile, &e)) {
                abort_child(StageCode::Rlimits, e);
            }
            rep.rlimits_applied = true;

            // 3. NoNewPrivs (prerequisite for unprivileged Landlock and seccomp).
            if (inject_stage == StageCode::NoNewPrivs) abort_child(StageCode::NoNewPrivs, EPERM);
            if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
                abort_child(StageCode::NoNewPrivs, errno);
            }
            rep.no_new_privs = true;

            // 4. Landlock filesystem confinement.
            if (inject_stage == StageCode::Landlock) abort_child(StageCode::Landlock, ENOSYS);
            if (!apply_landlock(ro_ptrs.data(), ro_ptrs.size(), rw_ptrs.data(), rw_ptrs.size(),
                                e)) {
                abort_child(StageCode::Landlock, e);
            }
            rep.landlock = true;

            // 5. Seccomp-BPF syscall filter.
            if (inject_stage == StageCode::Seccomp) abort_child(StageCode::Seccomp, ENOSYS);
            if (!apply_seccomp_bpf(e)) {
                abort_child(StageCode::Seccomp, e);
            }
            rep.seccomp = true;

            if (profile == ExecutionProfile::Sandboxed) {
                rep.env_sanitized = true;
            }
        }

        // Report verified kernel enforcement back to parent BEFORE exec.
        rep.ok = true;
        (void)write_exact(status_pipe[1], &rep, sizeof(rep));
        ::close(status_pipe[1]);

        // Exec /bin/sh -c cmd. If exec fails, write errno to exec_pipe (which
        // otherwise closes automatically via O_CLOEXEC on successful exec!).
        if (profile == ExecutionProfile::Sandboxed) {
            char* const argv[] = {const_cast<char*>("sh"), const_cast<char*>("-c"),
                                  const_cast<char*>(cmd_cstr), nullptr};
            ::execve("/bin/sh", argv, const_cast<char* const*>(clean_env_ptrs.data()));
        } else {
            ::execl("/bin/sh", "sh", "-c", cmd_cstr, static_cast<char*>(nullptr));
        }
        const int exec_err = errno;
        (void)write_exact(exec_pipe[1], &exec_err, sizeof(exec_err));
        ::close(exec_pipe[1]);
        ::_exit(127);
    }

    // ---- parent process ----
    ::close(out_pipe[1]);
    ::close(status_pipe[1]);
    ::close(exec_pipe[1]);

    // 1. Read verified enforcement report from child (blocks only until child
    //    finishes pre-exec setup or aborts).
    ChildReport rep;
    const bool got_rep = read_exact(status_pipe[0], &rep, sizeof(rep));
    ::close(status_pipe[0]);

    result.enforced.rlimits_applied = rep.rlimits_applied;
    result.enforced.no_new_privs = rep.no_new_privs;
    result.enforced.user_ns = rep.user_ns;
    result.enforced.net_ns = rep.net_ns;
    result.enforced.mount_ns = rep.mount_ns;
    result.enforced.landlock = rep.landlock;
    result.enforced.seccomp = rep.seccomp;
    result.enforced.env_sanitized = rep.env_sanitized;

    if (!got_rep || !rep.ok) {
        ::close(exec_pipe[0]);
        ::close(out_pipe[0]);
        int st = 0;
        while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        result.enforced.failure_stage =
            got_rep ? stage_name(rep.failed_stage) : "child_handshake";
        result.enforced.failure_errno = got_rep ? rep.err : EPIPE;
        result.refused = (profile != ExecutionProfile::Full &&
                          rep.failed_stage != StageCode::Chdir &&
                          rep.failed_stage != StageCode::Exec);
        result.spawned = false;
        result.sandboxed = false;
        result.ok = false;
        result.error = std::string(result.refused ? "isolation refused (" : "launch failed (") +
                       result.enforced.failure_stage + "): " +
                       std::strerror(result.enforced.failure_errno);
        journal_process_event(journal, opt, result, cmd);
        return result;
    }

    // 2. Check exec_pipe: EOF (0 bytes) means execve/execl succeeded!
    int exec_err = 0;
    const ssize_t er = ::read(exec_pipe[0], &exec_err, sizeof(exec_err));
    ::close(exec_pipe[0]);
    if (er == static_cast<ssize_t>(sizeof(exec_err)) && exec_err != 0) {
        ::close(out_pipe[0]);
        int st = 0;
        while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        result.enforced.failure_stage = "exec";
        result.enforced.failure_errno = exec_err;
        result.spawned = false;
        result.sandboxed = false;
        result.ok = false;
        result.error = std::string("exec failed: ") + std::strerror(exec_err);
        journal_process_event(journal, opt, result, cmd);
        return result;
    }

    result.spawned = true;
    // Honest sandboxed claim: true ONLY if every required restriction for the
    // requested profile was verified enforced by the kernel before exec.
    if (profile == ExecutionProfile::Restricted) {
        result.sandboxed = result.enforced.rlimits_applied && result.enforced.no_new_privs &&
                           result.enforced.net_ns && result.enforced.landlock &&
                           result.enforced.seccomp;
    } else if (profile == ExecutionProfile::Sandboxed) {
        result.sandboxed = result.enforced.rlimits_applied && result.enforced.no_new_privs &&
                           result.enforced.net_ns && result.enforced.mount_ns &&
                           result.enforced.landlock && result.enforced.seccomp &&
                           result.enforced.env_sanitized;
    } else {
        result.sandboxed = false;
    }

    journal_process_event(journal, opt, result, cmd);

    // 3. Bounded non-blocking output capture with timeout and cancellation.
    const int fl = ::fcntl(out_pipe[0], F_GETFL, 0);
    if (fl >= 0) (void)::fcntl(out_pipe[0], F_SETFL, fl | O_NONBLOCK);

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(opt.timeout_ms);
    char buf[4096];
    bool eof = false;
    auto drain_chunk = [&](const char* data, std::size_t len) {
        if (result.output.size() < opt.max_output_bytes) {
            const std::size_t take =
                std::min<std::size_t>(len, opt.max_output_bytes - result.output.size());
            result.output.append(data, take);
            if (take < len) result.output_truncated = true;
        } else {
            result.output_truncated = true;
        }
    };

    while (!eof) {
        const bool want_cancel =
            (opt.cancel && opt.cancel->load(std::memory_order_acquire)) ||
            (opt.cancel2 && opt.cancel2->load(std::memory_order_acquire)) ||
            (opt.cancel3 && opt.cancel3->load(std::memory_order_acquire));
        if (want_cancel) {
            result.cancelled = true;
            ::kill(-pid, SIGTERM);
            break;
        }
        int wait_ms = 50;
        if (opt.timeout_ms > 0) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                result.timed_out = true;
                ::kill(-pid, SIGTERM);
                break;
            }
            const auto rem =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            wait_ms = static_cast<int>(rem < 50 ? rem : 50);
        }
        struct pollfd pfd { out_pipe[0], POLLIN | POLLHUP | POLLERR, 0 };
        const int pr = ::poll(&pfd, 1, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            int st = 0;
            if (::waitpid(pid, &st, WNOHANG) == pid) {
                for (;;) {
                    const ssize_t n = ::read(out_pipe[0], buf, sizeof(buf));
                    if (n <= 0) break;
                    drain_chunk(buf, static_cast<std::size_t>(n));
                }
                ::close(out_pipe[0]);
                if (WIFEXITED(st)) {
                    result.exit_code = WEXITSTATUS(st);
                    result.ok = (result.exit_code == 0);
                } else if (WIFSIGNALED(st)) {
                    result.exit_code = 128 + WTERMSIG(st);
                    result.error =
                        "command terminated by signal " + std::to_string(WTERMSIG(st));
                }
                if (result.output_truncated) result.output += "\n[output truncated]";
                return result;
            }
            continue;
        }
        for (;;) {
            const ssize_t n = ::read(out_pipe[0], buf, sizeof(buf));
            if (n > 0) {
                drain_chunk(buf, static_cast<std::size_t>(n));
            } else if (n == 0) {
                eof = true;
                break;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else if (errno == EINTR) {
                continue;
            } else {
                eof = true;
                break;
            }
        }
    }
    ::close(out_pipe[0]);

    int status = 0;
    if (result.timed_out || result.cancelled) {
        bool reaped = false;
        for (int i = 0; i < 10; ++i) {
            if (::waitpid(pid, &status, WNOHANG) == pid) {
                reaped = true;
                break;
            }
            ::usleep(20000);
        }
        if (!reaped) {
            ::kill(-pid, SIGKILL);
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        }
        result.ok = false;
        result.error = result.cancelled ? "command cancelled" : "command timed out";
    } else {
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        if (WIFEXITED(status)) {
            result.exit_code = WEXITSTATUS(status);
            result.ok = (result.exit_code == 0);
        } else if (WIFSIGNALED(status)) {
            result.exit_code = 128 + WTERMSIG(status);
            result.error = "command terminated by signal " + std::to_string(WTERMSIG(status));
        }
    }
    if (result.output_truncated) result.output += "\n[output truncated]";
    return result;
}

SandboxResult run_sandboxed(const std::string& workspace,
                            const std::string& cmd,
                            ExecutionProfile profile,
                            Journal* journal) {
    return run_sandboxed(workspace, cmd, profile, SandboxOptions{}, journal);
}

}  // namespace execution
}  // namespace dd