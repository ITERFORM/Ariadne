$(BUILD)/dd_execution_graph_tests: $(CORE) $(TOOLS) $(EXECUTION) $(SHA256) include/dd/execution/graph.hpp include/dd/execution/validate.hpp tests/execution_graph_test.cpp
	$(CXX) $(CXXFLAGS) $(CORE) $(TOOLS) $(EXECUTION) $(SHA256) tests/execution_graph_test.cpp -pthread -o $(BUILD)/dd_execution_graph_tests

TEST_BINS += $(BUILD)/dd_execution_graph_tests
