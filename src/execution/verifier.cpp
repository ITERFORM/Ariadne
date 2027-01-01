// W8/W14/W15 — independent verification adapters and commit gate. Command
// checks execute through the single unified supervised process launcher in
// dd/execution/sandbox.hpp (never raw std::system()).
#include "dd/execution/verifier.hpp"
#include "dd/execution/sandbox.hpp"

#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace dd {
namespace execution {

namespace {

SandboxResult run_verifier_cmd(const std::string& workspace, const std::string& cmd,
                               ExecutionProfile profile = ExecutionProfile::Full) {
    SandboxOptions opt;
    opt.timeout_ms = 60000;
    opt.max_output_bytes = 64u << 10;
    return run_sandboxed(workspace, cmd, profile, opt, nullptr);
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

VerifyResult workspace_file_invariant(const std::string& invariant, const std::string& workspace) {
    namespace fs = std::filesystem;
    const auto kind_end = invariant.find(':');
    if (kind_end == std::string::npos) return {false, "malformed invariant", "malformed invariant"};
    const bool contains = invariant.starts_with("file_contains:");
    const auto separator = contains ? invariant.find("||", kind_end + 1) : std::string::npos;
    const auto fail = [](const std::string& why) { return VerifyResult{false, why, why}; };
    if ((contains && (separator == std::string::npos || separator + 2 == invariant.size())) ||
        (!contains && !invariant.starts_with("file_exists:")))
        return fail("malformed file invariant");
    fs::path path(invariant.substr(kind_end + 1, separator == std::string::npos
                                                     ? separator : separator - kind_end - 1));
    std::error_code ec;
    const auto root = fs::absolute(workspace.empty() ? "." : workspace, ec).lexically_normal();
    if (ec) return fail("workspace unavailable");
    if (path.is_absolute()) path = path.lexically_relative(root);
    if (path.empty() || path.native().find('\0') != std::string::npos)
        return fail("invalid workspace file");
    const int root_fd = ::open(root.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (root_fd < 0) return fail("workspace unavailable");
    struct open_how how {};
    how.flags = O_CLOEXEC | (contains ? O_RDONLY | O_NONBLOCK : O_PATH);
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS;
    const int fd = static_cast<int>(::syscall(SYS_openat2, root_fd, path.c_str(), &how, sizeof(how)));
    ::close(root_fd);
    if (fd < 0) return fail("workspace file missing or inaccessible: " + path.string());
    struct stat status {};
    if (::fstat(fd, &status) != 0 || !S_ISREG(status.st_mode)) {
        ::close(fd);
        return fail("verification requires a regular workspace file");
    }

    bool matched = !contains;
    if (contains) {
        const std::string needle = invariant.substr(separator + 2);
        constexpr std::size_t limit = 4u << 20;
        std::string buffer;
        for (char chunk[4096]; buffer.size() < limit;) {
            const auto count = ::read(fd, chunk, std::min(sizeof(chunk), limit - buffer.size()));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) break;
            const auto start = buffer.size() > needle.size() ? buffer.size() - needle.size() : 0;
            buffer.append(chunk, static_cast<std::size_t>(count));
            if (buffer.find(needle, start) != std::string::npos) { matched = true; break; }
        }
    }
    ::close(fd);
    if (matched) return {true, "verified workspace file: " + path.string(), {}};
    return fail("pattern absent from first 4 MiB of workspace file: " + path.string());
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
                            const std::string& build_command, ExecutionProfile profile) {
    VerifyResult r;
    const SandboxResult c = run_verifier_cmd(workspace, build_command, profile);
    if (!c.spawned) {
        r.reason = "build could not run: " + c.error;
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
                           const std::string& test_command, ExecutionProfile profile) {
    VerifyResult r;
    const SandboxResult c = run_verifier_cmd(workspace, test_command, profile);
    if (!c.spawned) {
        r.reason = "test could not run: " + c.error;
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
                              const std::string& expected_pattern, ExecutionProfile profile) {
    VerifyResult r;
    const SandboxResult c = run_verifier_cmd(workspace, runtime_command, profile);
    if (!c.spawned) {
        r.reason = "runtime command could not run: " + c.error;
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

VerifyResult invariant_verifier(const std::string& invariant, const std::string& workspace,
                                ExecutionProfile profile) {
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
        const SandboxResult c = run_verifier_cmd(workspace, arg, profile);
        if (!c.spawned) {
            r.reason = "command could not run: " + c.error;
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
                 const core::Json* tool_result, ExecutionProfile profile, bool proposal_checks) {
    for (const auto& check : acceptance_checks) {
        const auto colon = check.find(':');
        if (colon == std::string::npos) {
            evidence.push_back("malformed check: " + check);
            return false;
        }

        const std::string adapter = check.substr(0, colon);
        const std::string args = check.substr(colon + 1);

        VerifyResult r;
        if (proposal_checks && adapter != "invariant" && !(adapter == "result" && args == "ok")) {
            evidence.push_back("proposal acceptance check requires a shell-free predicate");
            return false;
        }
        if (adapter == "build") {
            r = build_verifier(workspace, args, profile);
        } else if (adapter == "test") {
            r = test_verifier(workspace, args, profile);
        } else if (adapter == "runtime") {
            const auto sep = args.find("||");
            if (sep != std::string::npos) {
                r = runtime_verifier(workspace, args.substr(0, sep), args.substr(sep + 2), profile);
            } else {
                r = runtime_verifier(workspace, args, "", profile);
            }
        } else if (adapter == "invariant") {
            if (proposal_checks || (profile != ExecutionProfile::Full && args.starts_with("file_")))
                r = workspace_file_invariant(args, workspace);
            else r = invariant_verifier(args, workspace, profile);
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

bool parse_task_criterion(const std::string& criterion, TaskCriterion& out) {
    out = TaskCriterion{};

    if (criterion == "task:all_committed") {
        out.kind = TaskCriterion::Kind::AllCommitted;
        return true;
    }

    // "result:<node_id>:ok" — the referenced node must have Committed.
    if (criterion.rfind("result:", 0) == 0) {
        const std::string rest = criterion.substr(7);  // strlen("result:")
        const auto colon = rest.find(':');
        if (colon == std::string::npos || colon == 0) return false;
        const std::string node_id = rest.substr(0, colon);
        const std::string predicate = rest.substr(colon + 1);
        if (predicate != "ok") return false;
        out.kind = TaskCriterion::Kind::NodeResult;
        out.node_id = node_id;
        return true;
    }

    // "invariant:<expr>" — shell-free postconditions only. command_succeeds
    // runs a command and is therefore not a task criterion.
    if (criterion.rfind("invariant:", 0) == 0) {
        const std::string expr = criterion.substr(10);  // strlen("invariant:")
        const bool exists = expr.rfind("file_exists:", 0) == 0 && expr.size() > 12;
        const auto sep = expr.find("||");
        const bool contains = expr.rfind("file_contains:", 0) == 0 &&
                              sep != std::string::npos && sep > 14 && sep + 2 < expr.size();
        if (exists || contains) {
            out.kind = TaskCriterion::Kind::Invariant;
            out.invariant = expr;
            return true;
        }
        return false;
    }

    return false;
}

std::vector<TaskCriterionResult> verify_task_criteria(
    const std::vector<std::string>& criteria,
    const std::vector<std::pair<std::string, bool>>& node_commitment,
    const std::string& workspace) {
    std::vector<TaskCriterionResult> results;
    results.reserve(criteria.size());

    bool any_uncommitted = false;
    for (const auto& entry : node_commitment) {
        if (!entry.second) {
            any_uncommitted = true;
            break;
        }
    }

    for (const auto& criterion : criteria) {
        TaskCriterion c;
        if (!parse_task_criterion(criterion, c)) {
            // Validation rejects out-of-grammar criteria before a graph runs;
            // reaching here means a hand-built graph slipped one through, so
            // fail closed rather than trust it.
            results.push_back(TaskCriterionResult{false, "criterion outside grammar: " + criterion});
            continue;
        }

        switch (c.kind) {
            case TaskCriterion::Kind::AllCommitted: {
                const bool ok = !any_uncommitted;
                results.push_back(
                    TaskCriterionResult{ok, ok ? "all nodes committed" : "not every node committed"});
                break;
            }
            case TaskCriterion::Kind::NodeResult: {
                bool found = false;
                bool ok = false;
                for (const auto& entry : node_commitment) {
                    if (entry.first == c.node_id) {
                        found = true;
                        ok = entry.second;
                        break;
                    }
                }
                if (!found) {
                    results.push_back(
                        TaskCriterionResult{false, "criterion references unknown node: " + c.node_id});
                } else {
                    results.push_back(TaskCriterionResult{
                        ok, "node '" + c.node_id + "' " + (ok ? "committed" : "did not commit")});
                }
                break;
            }
            case TaskCriterion::Kind::Invariant: {
                const VerifyResult r = workspace_file_invariant(c.invariant, workspace);
                results.push_back(TaskCriterionResult{r.ok, r.evidence});
                break;
            }
        }
    }
    return results;
}

}  // namespace execution
}  // namespace dd