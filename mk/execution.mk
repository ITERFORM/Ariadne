$(BUILD)/dd_execution_graph_tests: $(CORE) $(TOOLS) $(EXECUTION) include/dd/execution/graph.hpp include/dd/execution/validate.hpp tests/execution_graph_test.cpp
	$(CXX) $(CXXFLAGS) $(CORE) $(TOOLS) $(EXECUTION) tests/execution_graph_test.cpp -pthread -o $(BUILD)/dd_execution_graph_tests

TEST_BINS += $(BUILD)/dd_execution_graph_tests

# W5 — the durable execution journal and the content-addressed artifact store.
# The journal frames records with crc32c and folds them back through the same
# node/task state machines the graph module owns, so it links those two against
# the core JSON and SHA-256 objects. It does not need the validator or the tool
# registry.
$(BUILD)/dd_execution_journal_tests: $(CORE) $(SHA256) src/core/crc32c.cpp src/execution/graph.cpp src/execution/journal.cpp src/execution/artifact.cpp include/dd/execution/journal.hpp include/dd/execution/artifact.hpp tests/execution_journal_test.cpp
	$(CXX) $(CXXFLAGS) $(CORE) $(SHA256) src/core/crc32c.cpp src/execution/graph.cpp src/execution/journal.cpp src/execution/artifact.cpp tests/execution_journal_test.cpp -pthread -o $(BUILD)/dd_execution_journal_tests

TEST_BINS += $(BUILD)/dd_execution_journal_tests

# W6 — deterministic scheduler: ready-node selection, stable ordering,
# conflict-aware batching, bounded concurrency, capability/budget recheck,
# cancellation, journal persistence, exactly-one-result. The scheduler drives
# W4's state machines, resolves operations through W3's registry contracts, and
# persists every state change through W5's journal.
$(BUILD)/dd_execution_scheduler_tests: $(CORE) $(TOOLS) $(EXECUTION) include/dd/execution/scheduler.hpp tests/execution_scheduler_test.cpp
	$(CXX) $(CXXFLAGS) $(CORE) $(TOOLS) $(EXECUTION) tests/execution_scheduler_test.cpp -pthread -o $(BUILD)/dd_execution_scheduler_tests

TEST_BINS += $(BUILD)/dd_execution_scheduler_tests

# W8 — verification adapters: independent checks that run after the execution
# fabric has committed a node. The adapters are pure functions of their inputs;
# the commit gate runs the adapters in order and returns true only when all pass.
$(BUILD)/dd_execution_verifier_tests: $(CORE) $(TOOLS) $(EXECUTION) include/dd/execution/verifier.hpp tests/execution_verifier_test.cpp
	$(CXX) $(CXXFLAGS) $(CORE) $(TOOLS) $(EXECUTION) tests/execution_verifier_test.cpp -pthread -o $(BUILD)/dd_execution_verifier_tests

TEST_BINS += $(BUILD)/dd_execution_verifier_tests

# W9 — OS isolation and capability enforcement. The sandbox module provides
# restricted execution profiles that control what commands can be run, sets
# resource limits, and tracks sandbox state in the journal.
$(BUILD)/dd_execution_sandbox_tests: $(CORE) $(TOOLS) $(EXECUTION) include/dd/execution/sandbox.hpp tests/execution_sandbox_test.cpp
	$(CXX) $(CXXFLAGS) $(CORE) $(TOOLS) $(EXECUTION) tests/execution_sandbox_test.cpp -pthread -o $(BUILD)/dd_execution_sandbox_tests

TEST_BINS += $(BUILD)/dd_execution_sandbox_tests

# W10 — resource telemetry: the measuring half of resource-aware scheduling.
# Sampling reads /proc and getrusage and never throws; baselines are small
# JSON files compared by ratio and verdict. No policy lives here.
$(BUILD)/dd_execution_telemetry_tests: $(CORE) $(TOOLS) $(EXECUTION) include/dd/execution/telemetry.hpp tests/execution_telemetry_test.cpp
	$(CXX) $(CXXFLAGS) $(CORE) $(TOOLS) $(EXECUTION) tests/execution_telemetry_test.cpp -pthread -o $(BUILD)/dd_execution_telemetry_tests

TEST_BINS += $(BUILD)/dd_execution_telemetry_tests

# W10 — causal observability: the read side of the journal. correlate() joins
# one task's records into per-operation chains; replay_report() is the
# deterministic verifier report (two in-process replays must agree byte for
# byte) with telemetry aggregates and an optional baseline comparison.
$(BUILD)/dd_execution_trace_tests: $(CORE) $(TOOLS) $(EXECUTION) include/dd/execution/trace.hpp tests/execution_trace_test.cpp
	$(CXX) $(CXXFLAGS) $(CORE) $(TOOLS) $(EXECUTION) tests/execution_trace_test.cpp -pthread -o $(BUILD)/dd_execution_trace_tests

TEST_BINS += $(BUILD)/dd_execution_trace_tests

# W10 — the coordinator's durable trace: every fabric task gets its own journal
# directory, large results go to the artifact store with a hash reference in the
# journal, and the accepted graph carries its revision. Declines still fall
# through to the legacy path.
$(BUILD)/dd_execution_coordinator_tests: $(CORE) $(TOOLS) $(EXECUTION) include/dd/execution/coordinator.hpp tests/execution_coordinator_test.cpp
	$(CXX) $(CXXFLAGS) $(CORE) $(TOOLS) $(EXECUTION) tests/execution_coordinator_test.cpp -pthread -o $(BUILD)/dd_execution_coordinator_tests

TEST_BINS += $(BUILD)/dd_execution_coordinator_tests

# W17 — adversarial acceptance suite: hostile grants, tripwire bypass, journal
# write/sync faults, tool error envelopes, cancellation races, PID reuse/flock
# contention, unavailable isolation refusal, and real SIGKILL crash probes.
$(BUILD)/dd_execution_adversarial_tests: $(CORE) $(SKILLS) $(TOOLS) $(AGENT) $(EXECUTION) tests/execution_adversarial_test.cpp
	$(CXX) $(CXXFLAGS) $(CORE) $(SKILLS) $(TOOLS) $(AGENT) $(EXECUTION) tests/execution_adversarial_test.cpp -pthread -o $(BUILD)/dd_execution_adversarial_tests

TEST_BINS += $(BUILD)/dd_execution_adversarial_tests

$(BUILD)/dd_execution_adversarial_tsan: $(CORE) $(SKILLS) $(TOOLS) $(AGENT) $(EXECUTION) tests/execution_adversarial_test.cpp
	$(CXX) $(CXXFLAGS) -g -fsanitize=thread $(CORE) $(SKILLS) $(TOOLS) $(AGENT) $(EXECUTION) tests/execution_adversarial_test.cpp -pthread -o $(BUILD)/dd_execution_adversarial_tsan

TSAN_BINS += $(BUILD)/dd_execution_adversarial_tsan

$(BUILD)/dd_execution_adversarial_asan: $(CORE) $(SKILLS) $(TOOLS) $(AGENT) $(EXECUTION) tests/execution_adversarial_test.cpp
	$(CXX) $(CXXFLAGS) -O1 -g -Wno-maybe-uninitialized -fsanitize=address,undefined $(CORE) $(SKILLS) $(TOOLS) $(AGENT) $(EXECUTION) tests/execution_adversarial_test.cpp -pthread -o $(BUILD)/dd_execution_adversarial_asan

# W17 Phase 6 — end-to-end integration probe: proposal → execution → verification → learning → laboratory.
$(BUILD)/dd_e2e_tests: $(CORE) $(KNOWDEP) $(KNOWPOD) $(AGENT) $(THINTS) $(EXECUTION) $(TOOLRUN) $(LABORATORY) $(LEARN) tests/e2e_test.cpp
	$(CXX) $(CXXFLAGS) -fopenmp $(sort $(CORE) $(KNOWDEP) $(KNOWPOD) $(AGENT) $(THINTS) $(EXECUTION) $(TOOLRUN) $(LABORATORY) $(LEARN)) tests/e2e_test.cpp -pthread -lcurl -o $(BUILD)/dd_e2e_tests

TEST_BINS += $(BUILD)/dd_e2e_tests
