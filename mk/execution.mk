$(BUILD)/dd_execution_graph_tests: $(CORE) $(TOOLS) $(EXECUTION) $(SHA256) include/dd/execution/graph.hpp include/dd/execution/validate.hpp tests/execution_graph_test.cpp
	$(CXX) $(CXXFLAGS) $(CORE) $(TOOLS) $(EXECUTION) $(SHA256) tests/execution_graph_test.cpp -pthread -o $(BUILD)/dd_execution_graph_tests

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
$(BUILD)/dd_execution_scheduler_tests: $(CORE) $(TOOLS) $(EXECUTION) $(SHA256) include/dd/execution/scheduler.hpp tests/execution_scheduler_test.cpp
	$(CXX) $(CXXFLAGS) $(CORE) $(TOOLS) $(EXECUTION) $(SHA256) tests/execution_scheduler_test.cpp -pthread -o $(BUILD)/dd_execution_scheduler_tests

TEST_BINS += $(BUILD)/dd_execution_scheduler_tests
