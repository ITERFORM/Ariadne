# mk/desktop.mk — host-side isolated Podman desktop integration tests.

$(BUILD)/dd_desktop_tests: $(CORE) $(CONFIG) $(TOOLS) $(DESKTOP) include/dd/desktop/client.hpp include/dd/tools/desktop_tools.hpp include/dd/acp/tools.hpp tests/desktop_tools_test.cpp
	$(CXX) $(CXXFLAGS) $(sort $(CORE) $(CONFIG) $(TOOLS) $(DESKTOP)) tests/desktop_tools_test.cpp -pthread -o $(BUILD)/dd_desktop_tests

TEST_BINS += $(BUILD)/dd_desktop_tests
