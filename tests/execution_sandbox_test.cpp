// W9 — sandbox module tests. The sandbox module provides restricted execution
// profiles that control what commands can be run, sets resource limits, and
// tracks sandbox state in the journal.
#include "dd/execution/sandbox.hpp"

#include <cassert>
#include <cstdio>

using namespace dd::execution;

static void test_full_profile() {
    // A command that succeeds under the Full profile.
    SandboxResult r = run_sandboxed("", "true", ExecutionProfile::Full);
    assert(r.ok);
    assert(r.exit_code == 0);
    assert(!r.sandboxed);
    assert(r.profile == ExecutionProfile::Full);
}

static void test_restricted_profile() {
    // A command that succeeds under the Restricted profile.
    SandboxResult r = run_sandboxed("", "true", ExecutionProfile::Restricted);
    assert(r.ok);
    assert(r.exit_code == 0);
    assert(r.sandboxed);
    assert(r.profile == ExecutionProfile::Restricted);
}

static void test_sandboxed_profile() {
    // A command that succeeds under the Sandboxed profile.
    SandboxResult r = run_sandboxed("", "true", ExecutionProfile::Sandboxed);
    assert(r.ok);
    assert(r.exit_code == 0);
    assert(r.sandboxed);
    assert(r.profile == ExecutionProfile::Sandboxed);
}

static void test_failing_command() {
    // A command that fails under the Full profile.
    SandboxResult r = run_sandboxed("", "false", ExecutionProfile::Full);
    assert(!r.ok);
    assert(r.exit_code != 0);
}

static void test_is_sandboxed() {
    // The current process is not sandboxed (it was not started by
    // run_sandboxed).
    assert(!is_sandboxed());
}

int main() {
    test_full_profile();
    test_restricted_profile();
    test_sandboxed_profile();
    test_failing_command();
    test_is_sandboxed();
    std::printf("sandbox tests: all passed\n");
    return 0;
}