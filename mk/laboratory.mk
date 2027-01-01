# W11 — the architectural evolution laboratory: the journal record writers,
# the scorecard fold, the worktree candidate runner and the approval gate.
# The laboratory rides the execution fabric's journal, artifact store,
# telemetry comparator and commit gate, and scopes candidate commands through
# the same shell runner every tool command runs under — so it links those,
# not copies of them.
$(BUILD)/dd_laboratory_tests: $(CORE) $(TOOLS) $(THINTS) $(EXECUTION) $(TOOLRUN) $(LABORATORY) include/dd/laboratory/records.hpp include/dd/laboratory/runner.hpp include/dd/laboratory/gate.hpp tests/laboratory_test.cpp
	$(CXX) $(CXXFLAGS) $(CORE) $(TOOLS) $(THINTS) $(EXECUTION) $(TOOLRUN) $(LABORATORY) tests/laboratory_test.cpp -pthread -o $(BUILD)/dd_laboratory_tests

$(BUILD)/dd_laboratory_hypothesis_tests: $(CORE) $(TOOLS) $(THINTS) $(EXECUTION) $(TOOLRUN) $(LABORATORY) include/dd/laboratory/hypothesis.hpp tests/laboratory_hypothesis_test.cpp
	$(CXX) $(CXXFLAGS) $(CORE) $(TOOLS) $(THINTS) $(EXECUTION) $(TOOLRUN) $(LABORATORY) tests/laboratory_hypothesis_test.cpp -pthread -o $(BUILD)/dd_laboratory_hypothesis_tests

TEST_BINS += $(BUILD)/dd_laboratory_tests
TEST_BINS += $(BUILD)/dd_laboratory_hypothesis_tests
