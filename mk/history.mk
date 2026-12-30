# mk/history.mk — harness.jsonl session history & step-by-step replay tests.

$(BUILD)/dd_core_history_tests: $(CORE) include/dd/core/history.hpp tests/core_history_test.cpp
	$(CXX) $(CXXFLAGS) $(CORE) tests/core_history_test.cpp -o $(BUILD)/dd_core_history_tests

TEST_BINS += $(BUILD)/dd_core_history_tests
