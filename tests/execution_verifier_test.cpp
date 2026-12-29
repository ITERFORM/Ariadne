// W8 — verifier adapter tests. Each adapter is a pure function of its inputs;
// the commit gate runs the adapters in order and returns true only when all pass.
#include "dd/execution/verifier.hpp"

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>

using namespace dd::execution;

static void test_build_verifier() {
    // A command that succeeds.
    VerifyResult r = build_verifier("", "true");
    assert(r.ok);
    assert(!r.evidence.empty());

    // A command that fails.
    r = build_verifier("", "false");
    assert(!r.ok);
    assert(!r.reason.empty());
}

static void test_test_verifier() {
    // A command that succeeds.
    VerifyResult r = test_verifier("", "true");
    assert(r.ok);
    assert(!r.evidence.empty());

    // A command that fails.
    r = test_verifier("", "false");
    assert(!r.ok);
    assert(!r.reason.empty());
}

static void test_runtime_verifier() {
    // A command that succeeds.
    VerifyResult r = runtime_verifier("", "true");
    assert(r.ok);
    assert(!r.evidence.empty());

    // A command that fails.
    r = runtime_verifier("", "false");
    assert(!r.ok);
    assert(!r.reason.empty());
}

static void test_invariant_verifier() {
    // file_exists: a file that exists.
    {
        std::filesystem::path tmp = std::filesystem::temp_directory_path() / "ariadne_w8_test_exists";
        std::ofstream(tmp) << "test";
        VerifyResult r = invariant_verifier("file_exists:" + tmp.string());
        assert(r.ok);
        std::filesystem::remove(tmp);
    }

    // file_exists: a file that does not exist.
    {
        VerifyResult r = invariant_verifier("file_exists:/nonexistent/path/xyz");
        assert(!r.ok);
        assert(!r.reason.empty());
    }

    // command_succeeds: a command that succeeds.
    {
        VerifyResult r = invariant_verifier("command_succeeds:true");
        assert(r.ok);
    }

    // command_succeeds: a command that fails.
    {
        VerifyResult r = invariant_verifier("command_succeeds:false");
        assert(!r.ok);
        assert(!r.reason.empty());
    }

    // unknown kind.
    {
        VerifyResult r = invariant_verifier("unknown_kind:arg");
        assert(!r.ok);
        assert(!r.reason.empty());
    }
}

static void test_commit_gate() {
    // All checks pass.
    {
        std::vector<std::string> checks = {"build:true", "test:true"};
        std::vector<std::string> evidence;
        bool ok = commit_gate(checks, evidence);
        assert(ok);
        assert(evidence.size() == 2);
    }

    // One check fails.
    {
        std::vector<std::string> checks = {"build:true", "test:false"};
        std::vector<std::string> evidence;
        bool ok = commit_gate(checks, evidence);
        assert(!ok);
        assert(evidence.size() == 2);
    }

    // Unknown adapter.
    {
        std::vector<std::string> checks = {"unknown:arg"};
        std::vector<std::string> evidence;
        bool ok = commit_gate(checks, evidence);
        assert(!ok);
        assert(!evidence.empty());
    }

    // Malformed check.
    {
        std::vector<std::string> checks = {"no_colon"};
        std::vector<std::string> evidence;
        bool ok = commit_gate(checks, evidence);
        assert(!ok);
        assert(!evidence.empty());
    }
}

int main() {
    test_build_verifier();
    test_test_verifier();
    test_runtime_verifier();
    test_invariant_verifier();
    test_commit_gate();
    std::printf("verifier tests: all passed\n");
    return 0;
}