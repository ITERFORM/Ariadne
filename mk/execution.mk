$(BUILD)/dd_execution_graph_tests: $(CORE) $(TOOLS) $(EXECUTION) include/dd/execution/graph.hpp include/dd/execution/validate.hpp tests/execution_graph_test.cpp
	$(CXX) $(CXXFLAGS) $(CORE) $(TOOLS) $(EXECUTION) tests/execution_graph_test.cpp -pthread -o $(BUILD)/dd_execution_graph_tests

TEST_BINS += $(BUILD)/dd_execution_graph_tests

# W5 — the durable execution journal and the content-addressed artifact store.
# The journal frames records with crc32c and folds them back through the same
# node/task state machines the graph module owns, so it links those two against
# the core JSON and SHA-256 objects. It does not need the validator or the tool
# registry.
$(BUILD)/dd_execution_journal_tests: $(CORE) src/core/crc32c.cpp src/execution/graph.cpp src/execution/journal.cpp src/execution/artifact.cpp include/dd/execution/journal.hpp include/dd/execution/artifact.hpp tests/execution_journal_test.cpp
	$(CXX) $(CXXFLAGS) $(CORE) src/core/crc32c.cpp src/execution/graph.cpp src/execution/journal.cpp src/execution/artifact.cpp tests/execution_journal_test.cpp -pthread -o $(BUILD)/dd_execution_journal_tests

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
