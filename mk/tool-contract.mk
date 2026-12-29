$(BUILD)/dd_tool_contract_tests: $(CORE) $(TOOLS) include/dd/tools/contract.hpp tests/tools_contract_test.cpp
	$(CXX) $(CXXFLAGS) $(CORE) $(TOOLS) tests/tools_contract_test.cpp -pthread -o $(BUILD)/dd_tool_contract_tests

TEST_BINS += $(BUILD)/dd_tool_contract_tests