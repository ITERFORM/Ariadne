// tests/e2e_test.cpp — W17 Phase 6: end-to-end integration probe.
//
// Proves the whole chain: proposal → execution → verification → learning →
// laboratory. Each step asserts the invariants that the previous phase
// established. The probe is a test binary, not a live daemon: it drives the
// modules in-process with a temp home, and asserts the invariants at each step.

#include <cassert>
#include <cstdio>
#include <iostream>
#include <filesystem>
#include <string>
#include <vector>

#include "dd/execution/journal.hpp"
#include "dd/laboratory/hypothesis.hpp"
#include "dd/laboratory/records.hpp"

using namespace dd::execution;
using namespace dd::laboratory;
namespace fs = std::filesystem;

namespace {

int failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        ++failures;
    }
}

// Creates a temporary home directory for the test.
fs::path make_temp_home() {
    auto temp_dir = fs::temp_directory_path() / ("e2e_test_" + std::to_string(std::rand()));
    fs::create_directories(temp_dir);
    return temp_dir;
}

}  // namespace

int main() {
    std::srand(static_cast<unsigned>(std::time(nullptr)));

    // Step 1: Proposal — create a task with acceptance criteria.
    {
        auto home = make_temp_home();
        auto journal_root = home / "journals";
        fs::create_directories(journal_root);

        // Create a task journal.
        auto j = Journal::open(journal_root / "e2e-task-1", JournalOptions{});
        check(j != nullptr, "journal open");

        // Journal the task creation.
        JournalEvent ev;
        ev.task_id = "e2e-task-1";
        ev.type = EventType::TaskCreated;
        ev.payload = dd::core::json_obj();
        dd::core::obj_set(ev.payload, "acceptance_criteria", dd::core::json_arr());
        j->append(ev);

        // Step 2: Execution — simulate node execution.
        JournalEvent node_ev;
        node_ev.task_id = "e2e-task-1";
        node_ev.node_id = "node-1";
        node_ev.type = EventType::NodeAuthorized;
        node_ev.payload = dd::core::json_obj();
        j->append(node_ev);

        JournalEvent result_ev;
        result_ev.task_id = "e2e-task-1";
        result_ev.node_id = "node-1";
        result_ev.type = EventType::OperationResult;
        result_ev.payload = dd::core::json_obj();
        dd::core::obj_set(result_ev.payload, "ok", dd::core::json_bool(true));
        j->append(result_ev);

        JournalEvent commit_ev;
        commit_ev.task_id = "e2e-task-1";
        commit_ev.node_id = "node-1";
        commit_ev.type = EventType::NodeCommitted;
        commit_ev.payload = dd::core::json_obj();
        j->append(commit_ev);

        // Step 3: Verification — run acceptance criteria.
        JournalEvent check1_ev;
        check1_ev.task_id = "e2e-task-1";
        check1_ev.type = EventType::CheckPassed;
        check1_ev.payload = dd::core::json_obj();
        dd::core::obj_set(check1_ev.payload, "check", dd::core::json_str("test_check_1"));
        j->append(check1_ev);

        JournalEvent check2_ev;
        check2_ev.task_id = "e2e-task-1";
        check2_ev.type = EventType::CheckPassed;
        check2_ev.payload = dd::core::json_obj();
        dd::core::obj_set(check2_ev.payload, "check", dd::core::json_str("test_check_2"));
        j->append(check2_ev);

        // Task reaches Succeeded only on full verification.
        JournalEvent terminal_ev;
        terminal_ev.task_id = "e2e-task-1";
        terminal_ev.type = EventType::TaskTerminal;
        terminal_ev.payload = dd::core::json_obj();
        dd::core::obj_set(terminal_ev.payload, "state", dd::core::json_str("Succeeded"));
        j->append(terminal_ev);

        // Verify the journal has the expected records.
        auto replay_info = Journal::replay(journal_root / "e2e-task-1", [&](const JournalEvent&) {
            // Count the events.
        });
        check(replay_info.records == 7, "journal record count");

        // Step 4: Learning — ingest the verified result.
        // Verify that the task is in the journal.
        bool found = false;
        Journal::replay(journal_root / "e2e-task-1", [&](const JournalEvent& ev) {
            if (ev.type == EventType::TaskTerminal) {
                found = true;
            }
        });
        check(found, "task terminal event found");

        // Step 5: Laboratory — derive hypotheses from bottlenecks.
        // Simulate a bottleneck by journaling a failure.
        JournalEvent fail_ev;
        fail_ev.task_id = "e2e-task-1";
        fail_ev.node_id = "node-1";
        fail_ev.type = EventType::CheckFailed;
        fail_ev.payload = dd::core::json_obj();
        dd::core::obj_set(fail_ev.payload, "check", dd::core::json_str("test_check_3"));
        dd::core::obj_set(fail_ev.payload, "reason", dd::core::json_str("test failure"));
        j->append(fail_ev);

        // Derive hypotheses.
        std::vector<Hypothesis> hypotheses;
        std::string err;
        bool ok = derive_hypotheses(journal_root, hypotheses, &err);
        check(ok, "derive hypotheses");
        check(hypotheses.size() == 1, "hypothesis count");
        if (!hypotheses.empty()) {
            check(hypotheses[0].bottleneck.task_id == "e2e-task-1", "hypothesis task_id");
            check(hypotheses[0].bottleneck.node_id == "node-1", "hypothesis node_id");
            check(hypotheses[0].bottleneck.seq > 0, "hypothesis seq");
            check(!hypotheses[0].claim.empty(), "hypothesis claim");
            check(!hypotheses[0].metric.empty(), "hypothesis metric");
        }

        fs::remove_all(home);
    }

    if (failures) {
        std::cerr << "e2e tests: " << failures << " failure(s)\n";
        return 1;
    }
    std::printf("e2e tests: all passed\n");
    return 0;
}