// W9/W15 — real OS isolation and unified supervised launcher tests.
// Supports self-reexec helper modes (--probe-net, --probe-sandboxed) so we
// test real kernel socket(AF_INET) denial and /proc/self/status detection
// without any external python/curl dependencies.
#include "dd/execution/sandbox.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace dd::execution;
namespace fs = std::filesystem;

static int failures = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            ++failures;                                                      \
            std::cerr << "FAIL: " #cond " (line " << __LINE__ << ")\n";      \
        }                                                                    \
    } while (0)

static fs::path scratch_root() {
    const char* e = std::getenv("DD_TEST_TMP");
    std::error_code ec;
    fs::path p = fs::absolute(fs::path(e && *e ? e : "build/tmp") /
                                  ("sandbox-" + std::to_string(::getpid())),
                              ec);
    fs::create_directories(p, ec);
    return p;
}

static void test_full_profile(const fs::path& ws) {
    SandboxOptions opt;
    opt.timeout_ms = 5000;
    SandboxResult r = run_sandboxed(ws.string(), "echo hello_full && pwd", ExecutionProfile::Full,
                                    opt);
    CHECK(r.ok);
    CHECK(r.spawned);
    CHECK(!r.refused);
    CHECK(r.exit_code == 0);
    CHECK(!r.sandboxed);  // Full NEVER claims sandboxed
    CHECK(r.profile == ExecutionProfile::Full);
    CHECK(r.output.find("hello_full") != std::string::npos);
    CHECK(r.output.find(ws.filename().string()) != std::string::npos);

    // Non-zero exit code reported faithfully.
    SandboxResult fail = run_sandboxed(ws.string(), "echo err_out >&2; exit 7",
                                       ExecutionProfile::Full, opt);
    CHECK(!fail.ok);
    CHECK(fail.spawned);
    CHECK(fail.exit_code == 7);
    CHECK(fail.output.find("err_out") != std::string::npos);

    // Wall timeout kills runaway command cleanly.
    SandboxOptions topt;
    topt.timeout_ms = 150;
    SandboxResult to = run_sandboxed(ws.string(), "sleep 10", ExecutionProfile::Full, topt);
    CHECK(!to.ok);
    CHECK(to.timed_out);
    CHECK(to.error.find("timed out") != std::string::npos);

    // Cancellation flag stops running command.
    std::atomic<bool> cancel{false};
    SandboxOptions copt;
    copt.timeout_ms = 5000;
    copt.cancel = &cancel;
    std::thread stopper([&cancel] {
        ::usleep(80000);
        cancel.store(true, std::memory_order_release);
    });
    SandboxResult ca = run_sandboxed(ws.string(), "sleep 10", ExecutionProfile::Full, copt);
    stopper.join();
    CHECK(!ca.ok);
    CHECK(ca.cancelled);
}

static void test_fault_injection_fails_closed(const fs::path& ws) {
    const fs::path marker = ws / "must_not_exist.txt";
    const std::string cmd = "echo pwn > \"" + marker.string() + "\"";
    for (const char* stage :
         {"rlimits", "no_new_privs", "user_ns", "net_ns", "mount_ns", "landlock", "seccomp"}) {
        std::error_code ec;
        fs::remove(marker, ec);
        SandboxOptions opt;
        opt.inject_unavailable = stage;
        const SandboxResult r =
            run_sandboxed(ws.string(), cmd, ExecutionProfile::Sandboxed, opt);
        CHECK(!r.ok);
        CHECK(!r.spawned);
        CHECK(r.refused);
        CHECK(!r.sandboxed);
        CHECK(!fs::exists(marker, ec));  // command NEVER executed
        CHECK(r.error.find("isolation refused") != std::string::npos);
    }
}

static void test_live_isolation(const fs::path& base, const std::string& self_bin) {
    const fs::path ws = base / "ws";
    const fs::path outside = base / "outside";
    std::error_code ec;
    fs::create_directories(ws, ec);
    fs::create_directories(outside, ec);

    const HostIsolationCaps caps = probe_host_isolation();
    std::cout << "host isolation caps: rlimits=" << caps.rlimits
              << " nnp=" << caps.no_new_privs
              << " user_net_ns=" << caps.user_net_ns
              << " mount_ns=" << caps.mount_ns
              << " landlock=" << caps.landlock << "(abi=" << caps.landlock_abi << ")"
              << " seccomp=" << caps.seccomp << "\n";

    // Restricted profile: either genuinely enforced OR fails closed honestly.
    {
        const fs::path marker = ws / "restricted_ok.txt";
        SandboxResult r = run_sandboxed(ws.string(), "echo ok > restricted_ok.txt && echo ran",
                                        ExecutionProfile::Restricted);
        if (caps.supports(ExecutionProfile::Restricted)) {
            CHECK(r.ok);
            CHECK(r.spawned);
            CHECK(!r.refused);
            CHECK(r.sandboxed);
            CHECK(r.enforced.rlimits_applied);
            CHECK(r.enforced.no_new_privs);
            CHECK(r.enforced.net_ns);
            CHECK(r.enforced.landlock);
            CHECK(r.enforced.seccomp);
            CHECK(fs::exists(marker, ec));
            CHECK(r.output.find("ran") != std::string::npos);
        } else {
            // Host/outer container blocks a required primitive: MUST fail closed!
            CHECK(!r.ok);
            CHECK(!r.spawned);
            CHECK(r.refused);
            CHECK(!r.sandboxed);
            CHECK(!fs::exists(marker, ec));
        }
    }

    // Sandboxed profile: test full isolation + real adversarial escapes when supported.
    {
        ::setenv("DD_SANDBOX_SECRET_CANARY", "super_secret_token_999", 1);
        const fs::path inside_file = ws / "inside.txt";
        const fs::path outside_file = outside / "escaped.txt";

        SandboxOptions sopt;
        sopt.extra_ro_paths = {fs::path(self_bin).parent_path().string()};

        SandboxResult r =
            run_sandboxed(ws.string(), "echo inside_ok > inside.txt && cat inside.txt",
                          ExecutionProfile::Sandboxed, sopt);
        if (caps.supports(ExecutionProfile::Sandboxed)) {
            CHECK(r.ok);
            CHECK(r.spawned);
            CHECK(!r.refused);
            CHECK(r.sandboxed);
            CHECK(r.enforced.rlimits_applied);
            CHECK(r.enforced.no_new_privs);
            CHECK(r.enforced.net_ns);
            CHECK(r.enforced.mount_ns);
            CHECK(r.enforced.landlock);
            CHECK(r.enforced.seccomp);
            CHECK(r.enforced.env_sanitized);
            CHECK(fs::exists(inside_file, ec));
            CHECK(r.output.find("inside_ok") != std::string::npos);

            // 1. Landlock MUST block writing outside workspace!
            SandboxResult esc = run_sandboxed(
                ws.string(), "echo pwn > \"" + outside_file.string() + "\"",
                ExecutionProfile::Sandboxed, sopt);
            CHECK(!esc.ok);
            CHECK(esc.sandboxed);
            CHECK(!fs::exists(outside_file, ec));

            // 2. Environment sanitization MUST strip host secrets!
            SandboxResult env_chk =
                run_sandboxed(ws.string(), "env", ExecutionProfile::Sandboxed, sopt);
            CHECK(env_chk.ok);
            CHECK(env_chk.output.find("super_secret_token_999") == std::string::npos);
            CHECK(env_chk.output.find("DD_SANDBOX_SECRET_CANARY") == std::string::npos);

            // 3. Seccomp + net_ns MUST block AF_INET socket creation!
            SandboxResult net_chk = run_sandboxed(
                ws.string(), "\"" + self_bin + "\" --probe-net", ExecutionProfile::Sandboxed, sopt);
            CHECK(net_chk.ok);  // --probe-net exits 0 ONLY when AF_INET socket is denied with EPERM
            CHECK(net_chk.output.find("socket_blocked") != std::string::npos);

            // 4. is_sandboxed() MUST return true inside the sandboxed child!
            SandboxResult self_chk = run_sandboxed(
                ws.string(), "\"" + self_bin + "\" --probe-sandboxed",
                ExecutionProfile::Sandboxed, sopt);
            CHECK(self_chk.ok);
            CHECK(self_chk.output.find("is_sandboxed=1") != std::string::npos);
        } else {
            CHECK(!r.ok);
            CHECK(!r.spawned);
            CHECK(r.refused);
            CHECK(!r.sandboxed);
            CHECK(!fs::exists(inside_file, ec));
        }
        ::unsetenv("DD_SANDBOX_SECRET_CANARY");
    }
}

int main(int argc, char** argv) {
    if (argc >= 2 && std::strcmp(argv[1], "--probe-net") == 0) {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0 && errno == EPERM) {
            std::cout << "socket_blocked\n";
            return 0;
        }
        if (fd >= 0) ::close(fd);
        std::cerr << "UNEXPECTED: AF_INET socket succeeded or wrong errno=" << errno << "\n";
        return 1;
    }
    if (argc >= 2 && std::strcmp(argv[1], "--probe-sandboxed") == 0) {
        const bool sb = is_sandboxed();
        std::cout << "is_sandboxed=" << (sb ? 1 : 0) << "\n";
        return sb ? 0 : 1;
    }

    const fs::path base = scratch_root();
    const std::string self_bin = fs::absolute(fs::path(argv[0])).string();

    test_full_profile(base);
    test_fault_injection_fails_closed(base);
    test_live_isolation(base, self_bin);

    std::error_code ec;
    fs::remove_all(base, ec);

    if (failures == 0) {
        std::printf("sandbox tests: all passed\n");
        return 0;
    }
    std::fprintf(stderr, "sandbox tests: %d check(s) failed\n", failures);
    return 1;
}