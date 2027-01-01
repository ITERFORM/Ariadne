# dd::learn lifecycle: probation, active, dormant, retired
$(BUILD)/dd_learn_lifecycle_tests: $(CORE) $(KNOWDEP) $(KNOWPOD) $(LEARN) $(wildcard include/dd/know/*.hpp include/dd/learn/*.hpp) tests/learn_lifecycle_test.cpp tests/learn_tmp.hpp
	$(CXX) $(CXXFLAGS) -fopenmp -pipe $(sort $(CORE) $(KNOWDEP) $(KNOWPOD) $(LEARN)) tests/learn_lifecycle_test.cpp -pthread -lcurl -o $(BUILD)/dd_learn_lifecycle_tests

learn-lifecycle-test: $(BUILD)/dd_learn_lifecycle_tests
	./$(BUILD)/dd_learn_lifecycle_tests
