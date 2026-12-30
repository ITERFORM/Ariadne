// W8/W14 — independent verifier adapter and commit gate tests.
#include "dd/execution/verifier.hpp"

#include "dd/core/json.hpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include <unistd.h>

using namespace dd::execution;
namespace core = dd::core;
namespace fs = std::filesystem;

static fs::path scratch_dir() {
    const char* e = std::getenv("DD_TEST_TMP");
    fs::path p = fs::path(e && *e ? e : "build/tmp") /
                 ("verifier-" + std::to_string(::getpid()));
    std::error_code ec;
    fs::create_directories(p, ec);
    return p;
}

static void test_build_verifier(const fs::path& ws) {
    VerifyResult r = build_verifier(ws.string(), "true");
    assert(r.ok);
    assert(!r.evidence.empty());

    r = build_verifier(ws.string(), "false");
    assert(!r.ok);
    assert(!r.reason.empty());

    // Obeys workspace directory and captures output.
    r = build_verifier(ws.string(), "pwd");
    assert(r.ok);
    assert(r.evidence.find(ws.filename().string()) != std::string::npos);

    // Nonexistent workspace fails explicitly.
    r = build_verifier((ws / "does_not_exist").string(), "true");
    assert(!r.ok);
    assert(r.reason.find("workspace") != std::string::npos);
}

static void test_test_verifier(const fs::path& ws) {
    VerifyResult r = test_verifier(ws.string(), "echo all_green");
    assert(r.ok);
    assert(r.evidence.find("all_green") != std::string::npos);

    r = test_verifier(ws.string(), "echo boom >&2; exit 2");
    assert(!r.ok);
    assert(r.reason.find("exit 2") != std::string::npos);
    assert(r.reason.find("boom") != std::string::npos);
}

static void test_runtime_verifier(const fs::path& ws) {
    VerifyResult r = runtime_verifier(ws.string(), "true");
    assert(r.ok);
    assert(!r.evidence.empty());

    r = runtime_verifier(ws.string(), "false");
    assert(!r.ok);
    assert(!r.reason.empty());

    // W14: expected_pattern is enforced against captured output.
    r = runtime_verifier(ws.string(), "echo token_12345", "token_12345");
    assert(r.ok);
    assert(r.evidence.find("token_12345") != std::string::npos);

    r = runtime_verifier(ws.string(), "echo wrong_output", "token_12345");
    assert(!r.ok);
    assert(r.reason.find("expected pattern") != std::string::npos);
}

static void test_invariant_verifier(const fs::path& ws) {
    // file_exists: relative path resolved against workspace.
    {
        fs::path rel = ws / "present.txt";
        std::ofstream(rel) << "hello world";
        VerifyResult r = invariant_verifier("file_exists:present.txt", ws.string());
        assert(r.ok);

        VerifyResult c_ok =
            invariant_verifier("file_contains:present.txt||hello world", ws.string());
        assert(c_ok.ok);

        VerifyResult c_bad =
            invariant_verifier("file_contains:present.txt||missing_text", ws.string());
        assert(!c_bad.ok);
        fs::remove(rel);
    }

    // file_exists: missing file.
    {
        VerifyResult r = invariant_verifier("file_exists:missing_xyz", ws.string());
        assert(!r.ok);
        assert(!r.reason.empty());
    }

    // value_in_range: implemented and strict.
    {
        assert(invariant_verifier("value_in_range:0:10:5.5").ok);
        assert(invariant_verifier("value_in_range:-5:5:-5").ok);
        assert(!invariant_verifier("value_in_range:0:10:10.1").ok);
        assert(!invariant_verifier("value_in_range:0:10:-0.1").ok);
        assert(!invariant_verifier("value_in_range:10:0:5").ok);
        assert(!invariant_verifier("value_in_range:bad:args").ok);
    }

    // command_succeeds respects workspace.
    {
        fs::path marker = ws / "marker.ok";
        std::ofstream(marker) << "1";
        assert(invariant_verifier("command_succeeds:test -f marker.ok", ws.string()).ok);
        assert(!invariant_verifier("command_succeeds:false", ws.string()).ok);
        fs::remove(marker);
    }

    // unknown kind fails closed.
    {
        VerifyResult r = invariant_verifier("unknown_kind:arg", ws.string());
        assert(!r.ok);
        assert(!r.reason.empty());
    }
}

static void test_result_verifier() {
    const core::Json good = core::json_parse_strict(R"({"ok":true,"count":3,"tag":"v1"})");
    const core::Json err_str = core::json_parse_strict(R"({"error":"permission denied"})");
    const core::Json err_ok = core::json_parse_strict(R"({"ok":false})");
    const core::Json err_exit = core::json_parse_strict(R"({"cmd":"make","exit":2,"stdout":"fail"})");

    assert(!tool_result_has_error(good));
    assert(tool_result_has_error(err_str));
    assert(tool_result_has_error(err_ok));
    assert(tool_result_has_error(err_exit));

    assert(result_verifier("ok", &good).ok);
    assert(!result_verifier("ok", &err_str).ok);
    assert(!result_verifier("ok", &err_ok).ok);
    assert(!result_verifier("ok", &err_exit).ok);
    assert(!result_verifier("ok", nullptr).ok);

    assert(result_verifier("has:tag", &good).ok);
    assert(!result_verifier("has:absent", &good).ok);
    assert(result_verifier("equals:tag:v1", &good).ok);
    assert(!result_verifier("equals:tag:v2", &good).ok);
}

static void test_commit_gate(const fs::path& ws) {
    const core::Json good = core::json_parse_strict(R"({"ok":true})");
    const core::Json bad = core::json_parse_strict(R"({"error":"denied"})");

    // All checks pass, including runtime pattern and result:ok.
    {
        std::vector<std::string> checks = {
            "build:true", "test:true", "runtime:echo ready||ready", "result:ok"};
        std::vector<std::string> evidence;
        bool ok = commit_gate(checks, evidence, ws.string(), &good);
        assert(ok);
        assert(evidence.size() == 4);
    }

    // Runtime pattern mismatch fails commit gate even with exit 0.
    {
        std::vector<std::string> checks = {"runtime:echo nope||ready"};
        std::vector<std::string> evidence;
        bool ok = commit_gate(checks, evidence, ws.string(), &good);
        assert(!ok);
        assert(evidence.size() == 1);
    }

    // Tool error fails result:ok.
    {
        std::vector<std::string> checks = {"result:ok"};
        std::vector<std::string> evidence;
        bool ok = commit_gate(checks, evidence, ws.string(), &bad);
        assert(!ok);
    }

    // One check fails.
    {
        std::vector<std::string> checks = {"build:true", "test:false"};
        std::vector<std::string> evidence;
        bool ok = commit_gate(checks, evidence, ws.string(), &good);
        assert(!ok);
        assert(evidence.size() == 2);
    }

    // Unknown adapter and malformed check fail closed.
    {
        std::vector<std::string> checks = {"unknown:arg"};
        std::vector<std::string> evidence;
        assert(!commit_gate(checks, evidence, ws.string()));
    }
    {
        std::vector<std::string> checks = {"no_colon"};
        std::vector<std::string> evidence;
        assert(!commit_gate(checks, evidence, ws.string()));
    }
}

int main() {
    const fs::path ws = scratch_dir();
    test_build_verifier(ws);
    test_test_verifier(ws);
    test_runtime_verifier(ws);
    test_invariant_verifier(ws);
    test_result_verifier();
    test_commit_gate(ws);
    std::error_code ec;
    fs::remove_all(ws, ec);
    std::printf("verifier tests: all passed\n");
    return 0;
}