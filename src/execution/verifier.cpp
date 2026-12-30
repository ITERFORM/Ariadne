// W8/W14 — independent verification adapters and commit gate.
#include "dd/execution/verifier.hpp"

#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <poll.h>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>

namespace dd {
namespace execution {

namespace {

constexpr std::size_t kMaxCaptureBytes = 64u << 10;
constexpr long kDefaultTimeoutMs = 60000;

struct CmdOutcome {
    bool spawned = false;
    bool timed_out = false;
    int exit_code = -1;
    std::string output;
    std::string spawn_error;
};

// Bounded POSIX subprocess runner (no std::system()): forks into its own
// process group, chdirs into `workspace` (failing explicitly if chdir fails),
// captures combined stdout+stderr up to kMaxCaptureBytes, and enforces a
// wall-clock timeout with SIGTERM -> SIGKILL to the process group.
CmdOutcome run_supervised_cmd(const std::string& workspace, const std::string& cmd,
                              long timeout_ms = kDefaultTimeoutMs) {
    CmdOutcome out;
    if (cmd.empty()) {
        out.spawn_error = "empty command";
        return out;
    }
    if (!workspace.empty()) {
        std::error_code ec;
        if (!std::filesystem::is_directory(workspace, ec)) {
            out.spawn_error = "workspace does not exist or is not a directory: " + workspace;
            return out;
        }
    }

    int pipefd[2];
    if (::pipe2(pipefd, O_CLOEXEC) != 0) {
        out.spawn_error = std::string("pipe2 failed: ") + std::strerror(errno);
        return out;
    }
    int errpipe[2];
    if (::pipe2(errpipe, O_CLOEXEC) != 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        out.spawn_error = std::string("pipe2 failed: ") + std::strerror(errno);
        return out;
    }

    const pid_t pid = ::fork();
    if (pid < 0) {
        const int e = errno;
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        ::close(errpipe[0]);
        ::close(errpipe[1]);
        out.spawn_error = std::string("fork failed: ") + std::strerror(e);
        return out;
    }

    if (pid == 0) {
        // Child process.
        ::close(pipefd[0]);
        ::close(errpipe[0]);
        (void)::setpgid(0, 0);
        if (::dup2(pipefd[1], STDOUT_FILENO) < 0 || ::dup2(pipefd[1], STDERR_FILENO) < 0) {
            const int e = errno;
            (void)::write(errpipe[1], &e, sizeof(e));
            ::_exit(127);
        }
        ::close(pipefd[1]);

        if (!workspace.empty() && ::chdir(workspace.c_str()) != 0) {
            const int e = errno;
            (void)::write(errpipe[1], &e, sizeof(e));
            ::_exit(127);
        }

        // Redirect stdin from /dev/null so checks never block on TTY input.
        const int devnull = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (devnull >= 0) {
            (void)::dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) ::close(devnull);
        }

        ::execl("/bin/sh", "sh", "-c", cmd.c_str(), static_cast<char*>(nullptr));
        const int e = errno;
        (void)::write(errpipe[1], &e, sizeof(e));
        ::_exit(127);
    }

    // Parent process.
    ::close(pipefd[1]);
    ::close(errpipe[1]);

    // Check whether child failed before exec (chdir/dup2/execl).
    int child_errno = 0;
    const ssize_t er = ::read(errpipe[0], &child_errno, sizeof(child_errno));
    ::close(errpipe[0]);

    // Drain stdout+stderr with non-blocking poll up to timeout_ms.
    const int flags = ::fcntl(pipefd[0], F_GETFL, 0);
    if (flags >= 0) (void)::fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    char buf[4096];
    bool eof = false;
    bool truncated = false;
    while (!eof) {
        const auto now = std::chrono::steady_clock::now();
        int wait_ms = 50;
        if (timeout_ms > 0) {
            if (now >= deadline) {
                out.timed_out = true;
                ::kill(-pid, SIGTERM);
                break;
            }
            const auto rem =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            wait_ms = static_cast<int>(rem < 50 ? rem : 50);
        }
        struct pollfd pfd { pipefd[0], POLLIN | POLLHUP | POLLERR, 0 };
        const int pr = ::poll(&pfd, 1, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            int st = 0;
            if (::waitpid(pid, &st, WNOHANG) == pid) {
                // Drain any buffered pipe bytes then finish.
                for (;;) {
                    const ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
                    if (n <= 0) break;
                    if (out.output.size() < kMaxCaptureBytes) {
                        const std::size_t take =
                            std::min<std::size_t>(static_cast<std::size_t>(n),
                                                  kMaxCaptureBytes - out.output.size());
                        out.output.append(buf, take);
                        if (take < static_cast<std::size_t>(n)) truncated = true;
                    } else {
                        truncated = true;
                    }
                }
                ::close(pipefd[0]);
                if (er == static_cast<ssize_t>(sizeof(child_errno)) && child_errno != 0) {
                    out.spawn_error =
                        std::string("exec/chdir failed: ") + std::strerror(child_errno);
                    return out;
                }
                out.spawned = true;
                if (WIFEXITED(st)) out.exit_code = WEXITSTATUS(st);
                else if (WIFSIGNALED(st)) out.exit_code = 128 + WTERMSIG(st);
                if (truncated) out.output += "\n[output truncated]";
                return out;
            }
            continue;
        }
        for (;;) {
            const ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
            if (n > 0) {
                if (out.output.size() < kMaxCaptureBytes) {
                    const std::size_t take =
                        std::min<std::size_t>(static_cast<std::size_t>(n),
                                              kMaxCaptureBytes - out.output.size());
                    out.output.append(buf, take);
                    if (take < static_cast<std::size_t>(n)) truncated = true;
                } else {
                    truncated = true;
                }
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
    ::close(pipefd[0]);

    int status = 0;
    if (out.timed_out) {
        // Brief grace period after SIGTERM, then SIGKILL the process group.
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
    } else {
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }

    if (er == static_cast<ssize_t>(sizeof(child_errno)) && child_errno != 0) {
        out.spawn_error = std::string("exec/chdir failed: ") + std::strerror(child_errno);
        return out;
    }

    out.spawned = true;
    if (WIFEXITED(status)) out.exit_code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) out.exit_code = 128 + WTERMSIG(status);
    if (truncated) out.output += "\n[output truncated]";
    return out;
}

std::string excerpt(const std::string& s, std::size_t max_chars = 240) {
    if (s.empty()) return {};
    std::string clean;
    clean.reserve(std::min(s.size(), max_chars));
    for (char c : s) {
        if (clean.size() >= max_chars) break;
        clean.push_back((c == '\n' || c == '\r' || c == '\t') ? ' ' : c);
    }
    if (s.size() > max_chars) clean += "...";
    return clean;
}

std::filesystem::path resolve_against_workspace(const std::string& path_str,
                                                const std::string& workspace) {
    std::filesystem::path p(path_str);
    if (p.is_relative() && !workspace.empty()) return std::filesystem::path(workspace) / p;
    return p;
}

bool parse_finite_double(const std::string& s, double& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    errno = 0;
    const double v = std::strtod(s.c_str(), &end);
    if (errno != 0 || end == s.c_str() || *end != '\0' || !std::isfinite(v)) return false;
    out = v;
    return true;
}

}  // namespace

bool tool_result_has_error(const core::Json& payload, std::string* why) {
    if (payload.type != core::Json::Obj) return false;
    if (const core::Json* e = core::json_get(payload, "error")) {
        if (e->type == core::Json::Str && !e->str.empty()) {
            if (why) *why = e->str;
            return true;
        }
        if (e->type == core::Json::Bool && e->b) {
            if (why) *why = "tool reported error=true";
            return true;
        }
        if (e->type == core::Json::Obj) {
            if (why) *why = core::json_dump(*e);
            return true;
        }
    }
    if (const core::Json* ok = core::json_get(payload, "ok");
        ok && ok->type == core::Json::Bool && !ok->b) {
        if (why) *why = "tool reported ok=false";
        return true;
    }
    if (const core::Json* is_err = core::json_get(payload, "isError");
        is_err && is_err->type == core::Json::Bool && is_err->b) {
        if (why) *why = "tool reported isError=true";
        return true;
    }
    if (const core::Json* ex = core::json_get(payload, "exit");
        ex && ex->type == core::Json::Num && ex->num != 0.0) {
        if (why) *why = "command exited with status " + std::to_string(static_cast<long>(ex->num));
        return true;
    }
    return false;
}

VerifyResult build_verifier(const std::string& workspace,
                            const std::string& build_command) {
    VerifyResult r;
    const CmdOutcome c = run_supervised_cmd(workspace, build_command);
    if (!c.spawned) {
        r.reason = "build could not run: " + c.spawn_error;
        r.evidence = r.reason;
        return r;
    }
    if (c.timed_out) {
        r.reason = "build timed out";
        r.evidence = r.reason + (c.output.empty() ? "" : (": " + excerpt(c.output)));
        return r;
    }
    r.ok = (c.exit_code == 0);
    const std::string ex = excerpt(c.output);
    if (r.ok) {
        r.evidence = "build succeeded (exit 0)" + (ex.empty() ? "" : (": " + ex));
    } else {
        r.reason = "build failed (exit " + std::to_string(c.exit_code) + ")" +
                   (ex.empty() ? "" : (": " + ex));
        r.evidence = r.reason;
    }
    return r;
}

VerifyResult test_verifier(const std::string& workspace,
                           const std::string& test_command) {
    VerifyResult r;
    const CmdOutcome c = run_supervised_cmd(workspace, test_command);
    if (!c.spawned) {
        r.reason = "test could not run: " + c.spawn_error;
        r.evidence = r.reason;
        return r;
    }
    if (c.timed_out) {
        r.reason = "test timed out";
        r.evidence = r.reason + (c.output.empty() ? "" : (": " + excerpt(c.output)));
        return r;
    }
    r.ok = (c.exit_code == 0);
    const std::string ex = excerpt(c.output);
    if (r.ok) {
        r.evidence = "test succeeded (exit 0)" + (ex.empty() ? "" : (": " + ex));
    } else {
        r.reason = "test failed (exit " + std::to_string(c.exit_code) + ")" +
                   (ex.empty() ? "" : (": " + ex));
        r.evidence = r.reason;
    }
    return r;
}

VerifyResult runtime_verifier(const std::string& workspace,
                              const std::string& runtime_command,
                              const std::string& expected_pattern) {
    VerifyResult r;
    const CmdOutcome c = run_supervised_cmd(workspace, runtime_command);
    if (!c.spawned) {
        r.reason = "runtime command could not run: " + c.spawn_error;
        r.evidence = r.reason;
        return r;
    }
    if (c.timed_out) {
        r.reason = "runtime command timed out";
        r.evidence = r.reason + (c.output.empty() ? "" : (": " + excerpt(c.output)));
        return r;
    }
    const std::string ex = excerpt(c.output);
    if (c.exit_code != 0) {
        r.reason = "runtime command failed (exit " + std::to_string(c.exit_code) + ")" +
                   (ex.empty() ? "" : (": " + ex));
        r.evidence = r.reason;
        return r;
    }
    if (!expected_pattern.empty() && c.output.find(expected_pattern) == std::string::npos) {
        r.reason = "runtime output did not contain expected pattern '" + expected_pattern + "'" +
                   (ex.empty() ? " (output was empty)" : ("; got: " + ex));
        r.evidence = r.reason;
        return r;
    }
    r.ok = true;
    r.evidence = "runtime command succeeded (exit 0" +
                 (expected_pattern.empty() ? ")" : (", matched '" + expected_pattern + "')")) +
                 (ex.empty() ? "" : (": " + ex));
    return r;
}

VerifyResult invariant_verifier(const std::string& invariant, const std::string& workspace) {
    VerifyResult r;

    const auto colon = invariant.find(':');
    if (colon == std::string::npos) {
        r.reason = "invariant has no kind: " + invariant;
        r.evidence = r.reason;
        return r;
    }

    const std::string kind = invariant.substr(0, colon);
    const std::string arg = invariant.substr(colon + 1);

    if (kind == "file_exists") {
        const std::filesystem::path p = resolve_against_workspace(arg, workspace);
        std::error_code ec;
        r.ok = std::filesystem::exists(p, ec) && !ec;
        r.evidence = r.ok ? ("file exists: " + p.string()) : ("file missing: " + p.string());
        if (!r.ok) r.reason = r.evidence;
    } else if (kind == "file_contains") {
        const auto sep = arg.find("||");
        if (sep == std::string::npos || sep == 0 || sep + 2 >= arg.size()) {
            r.reason = "file_contains requires '<path>||<needle>': " + arg;
            r.evidence = r.reason;
            return r;
        }
        const std::filesystem::path p = resolve_against_workspace(arg.substr(0, sep), workspace);
        const std::string needle = arg.substr(sep + 2);
        std::ifstream f(p, std::ios::binary);
        if (!f.is_open()) {
            r.reason = "file unreadable: " + p.string();
            r.evidence = r.reason;
            return r;
        }
        std::ostringstream ss;
        ss << f.rdbuf();
        const std::string content = ss.str();
        r.ok = content.find(needle) != std::string::npos;
        r.evidence = r.ok ? ("file contains pattern: " + p.string())
                          : ("file missing pattern '" + needle + "': " + p.string());
        if (!r.ok) r.reason = r.evidence;
    } else if (kind == "value_in_range") {
        const auto c1 = arg.find(':');
        const auto c2 = c1 == std::string::npos ? std::string::npos : arg.find(':', c1 + 1);
        double lo = 0.0, hi = 0.0, val = 0.0;
        if (c1 == std::string::npos || c2 == std::string::npos ||
            !parse_finite_double(arg.substr(0, c1), lo) ||
            !parse_finite_double(arg.substr(c1 + 1, c2 - c1 - 1), hi) ||
            !parse_finite_double(arg.substr(c2 + 1), val) || lo > hi) {
            r.reason = "malformed value_in_range (expected min:max:actual): " + arg;
            r.evidence = r.reason;
            return r;
        }
        r.ok = (val >= lo && val <= hi);
        r.evidence = r.ok ? ("value in range: " + arg) : ("value out of range: " + arg);
        if (!r.ok) r.reason = r.evidence;
    } else if (kind == "command_succeeds") {
        const CmdOutcome c = run_supervised_cmd(workspace, arg);
        if (!c.spawned) {
            r.reason = "command could not run: " + c.spawn_error;
            r.evidence = r.reason;
            return r;
        }
        if (c.timed_out) {
            r.reason = "command timed out: " + arg;
            r.evidence = r.reason;
            return r;
        }
        r.ok = (c.exit_code == 0);
        const std::string ex = excerpt(c.output);
        r.evidence = r.ok ? ("command succeeded: " + arg + (ex.empty() ? "" : (": " + ex)))
                          : ("command failed (exit " + std::to_string(c.exit_code) + "): " + arg +
                             (ex.empty() ? "" : (": " + ex)));
        if (!r.ok) r.reason = r.evidence;
    } else {
        r.reason = "unknown invariant kind: " + kind;
        r.evidence = r.reason;
    }

    return r;
}

VerifyResult result_verifier(const std::string& predicate, const core::Json* tool_result) {
    VerifyResult r;
    if (!tool_result) {
        r.reason = "no tool result available for result verification";
        r.evidence = r.reason;
        return r;
    }
    if (predicate == "ok") {
        std::string err_why;
        if (tool_result_has_error(*tool_result, &err_why)) {
            r.reason = "tool result reported error: " + err_why;
            r.evidence = r.reason;
            return r;
        }
        if (tool_result->type == core::Json::Null) {
            r.reason = "tool result is null";
            r.evidence = r.reason;
            return r;
        }
        r.ok = true;
        r.evidence = "tool result verified ok";
        return r;
    }
    if (predicate.rfind("has:", 0) == 0) {
        const std::string key = predicate.substr(4);
        if (key.empty() || tool_result->type != core::Json::Obj ||
            core::json_get(*tool_result, key.c_str()) == nullptr) {
            r.reason = "tool result missing key '" + key + "'";
            r.evidence = r.reason;
            return r;
        }
        r.ok = true;
        r.evidence = "tool result has key '" + key + "'";
        return r;
    }
    if (predicate.rfind("equals:", 0) == 0) {
        const std::string rest = predicate.substr(7);
        const auto colon = rest.find(':');
        if (colon == std::string::npos || colon == 0) {
            r.reason = "malformed result equals check: " + predicate;
            r.evidence = r.reason;
            return r;
        }
        const std::string key = rest.substr(0, colon);
        const std::string want = rest.substr(colon + 1);
        if (tool_result->type != core::Json::Obj) {
            r.reason = "tool result is not a JSON object";
            r.evidence = r.reason;
            return r;
        }
        const core::Json* v = core::json_get(*tool_result, key.c_str());
        if (!v) {
            r.reason = "tool result missing key '" + key + "'";
            r.evidence = r.reason;
            return r;
        }
        std::string got;
        if (v->type == core::Json::Str) got = v->str;
        else got = core::json_dump(*v);
        if (got != want) {
            r.reason = "tool result '" + key + "' expected '" + want + "', got '" + got + "'";
            r.evidence = r.reason;
            return r;
        }
        r.ok = true;
        r.evidence = "tool result '" + key + "' == '" + want + "'";
        return r;
    }
    r.reason = "unknown result predicate: " + predicate;
    r.evidence = r.reason;
    return r;
}

bool commit_gate(const std::vector<std::string>& acceptance_checks,
                 std::vector<std::string>& evidence,
                 const std::string& workspace,
                 const core::Json* tool_result) {
    for (const auto& check : acceptance_checks) {
        const auto colon = check.find(':');
        if (colon == std::string::npos) {
            evidence.push_back("malformed check: " + check);
            return false;
        }

        const std::string adapter = check.substr(0, colon);
        const std::string args = check.substr(colon + 1);

        VerifyResult r;
        if (adapter == "build") {
            r = build_verifier(workspace, args);
        } else if (adapter == "test") {
            r = test_verifier(workspace, args);
        } else if (adapter == "runtime") {
            const auto sep = args.find("||");
            if (sep != std::string::npos) {
                r = runtime_verifier(workspace, args.substr(0, sep), args.substr(sep + 2));
            } else {
                r = runtime_verifier(workspace, args);
            }
        } else if (adapter == "invariant") {
            r = invariant_verifier(args, workspace);
        } else if (adapter == "result") {
            r = result_verifier(args, tool_result);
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