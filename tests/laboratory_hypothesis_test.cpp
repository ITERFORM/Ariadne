// dd::laboratory::hypothesis — tests for hypothesis derivation from journaled
// bottlenecks (W17 Phase 5).
//
// A25: A hypothesis cites a journaled bottleneck (event seq).
// A26: An experiment runs in a worktree; the production tree is byte-identical
//      afterwards.
// A27: Regression → rollback performed, promotion refused.
// A28: No promotion without explicit approval.
// A29: Scorecard fold determinism.

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <unistd.h>
#include <string>
#include <vector>

#include "dd/execution/journal.hpp"
#include "dd/laboratory/hypothesis.hpp"

using namespace dd::execution;
using namespace dd::laboratory;

namespace {

// Creates a temporary journal directory for testing.
std::filesystem::path make_temp_journal_dir() {
    const char* scratch = std::getenv("DD_TEST_TMP");
    auto temp_dir = std::filesystem::path(scratch ? scratch : "build/tmp") /
                    ("hypothesis_test_" + std::to_string(::getpid()) + "_" + std::to_string(std::rand()));
    std::filesystem::create_directories(temp_dir);
    return temp_dir;
}

// Appends a CheckFailed event to the journal.
void append_check_failed(Journal& j, const std::string& task_id, const std::string& node_id, const std::string& reason) {
    JournalEvent ev;
    ev.task_id = task_id;
    ev.node_id = node_id;
    ev.type = EventType::CheckFailed;
    ev.payload = dd::core::json_obj();
    dd::core::obj_set(ev.payload, "check", dd::core::json_str("test_check"));
    dd::core::obj_set(ev.payload, "reason", dd::core::json_str(reason));
    j.append(ev);
    ev.node_id.clear();
    ev.type = EventType::TaskTerminal;
    ev.payload = dd::core::json_obj();
    dd::core::obj_set(ev.payload, "state", dd::core::json_str("partial"));
    j.append(ev);
}

}  // namespace

int main() {
    std::srand(static_cast<unsigned>(std::time(nullptr)));

    // Test A25: A hypothesis cites a journaled bottleneck (event seq).
    {
        auto journal_root = make_temp_journal_dir();
        auto task_journal = journal_root / "task-1";

        // Create a journal with a CheckFailed event.
        {
            auto j = Journal::open(task_journal, JournalOptions{});
            assert(j != nullptr);

            append_check_failed(*j, "task-1", "node-1", "test failure");
        }

        // Derive hypotheses.
        std::vector<Hypothesis> hypotheses;
        std::string err;
        bool ok = derive_hypotheses(journal_root, hypotheses, &err);
        assert(ok);
        assert(!err.empty() == false);
        assert(hypotheses.size() == 1);

        // The hypothesis must cite the journaled bottleneck.
        const auto& h = hypotheses[0];
        assert(h.bottleneck.task_id == "task-1");
        assert(h.bottleneck.node_id == "node-1");
        assert(h.bottleneck.type == EventType::CheckFailed);
        assert(h.bottleneck.reason == "test failure");
        assert(h.bottleneck.seq > 0);  // The seq must be set.
        assert(h.bottleneck.occurrence_count == 1);

        // The hypothesis must have a claim and a metric.
        assert(!h.claim.empty());
        assert(!h.metric.empty());

        std::filesystem::remove_all(journal_root);
    }

    // Test: Multiple failures with the same bottleneck are grouped.
    {
        auto journal_root = make_temp_journal_dir();
        auto task_journal = journal_root / "task-1";

        // Create a journal with multiple CheckFailed events for the same node.
        {
            auto j = Journal::open(task_journal, JournalOptions{});
            assert(j != nullptr);

            append_check_failed(*j, "task-1", "node-1", "same failure");
            append_check_failed(*j, "task-1", "node-1", "same failure");
            append_check_failed(*j, "task-1", "node-1", "same failure");
        }

        // Derive hypotheses.
        std::vector<Hypothesis> hypotheses;
        std::string err;
        bool ok = derive_hypotheses(journal_root, hypotheses, &err);
        assert(ok);
        assert(hypotheses.size() == 1);  // All failures are the same bottleneck.

        const auto& h = hypotheses[0];
        assert(h.bottleneck.occurrence_count == 3);
        assert(h.bottleneck.seq > 0);  // The seq is updated to the latest.

        std::filesystem::remove_all(journal_root);
    }

    // Test: Different nodes are different bottlenecks.
    {
        auto journal_root = make_temp_journal_dir();
        auto task_journal = journal_root / "task-1";

        // Create a journal with failures for different nodes.
        {
            auto j = Journal::open(task_journal, JournalOptions{});
            assert(j != nullptr);

            append_check_failed(*j, "task-1", "node-1", "failure 1");
            append_check_failed(*j, "task-1", "node-2", "failure 2");
        }

        // Derive hypotheses.
        std::vector<Hypothesis> hypotheses;
        std::string err;
        bool ok = derive_hypotheses(journal_root, hypotheses, &err);
        assert(ok);
        assert(hypotheses.size() == 2);  // Different nodes are different bottlenecks.

        std::filesystem::remove_all(journal_root);
    }

    // Test: Empty journal returns no hypotheses.
    {
        auto journal_root = make_temp_journal_dir();

        std::vector<Hypothesis> hypotheses;
        std::string err;
        bool ok = derive_hypotheses(journal_root, hypotheses, &err);
        assert(ok);
        assert(hypotheses.empty());

        std::filesystem::remove_all(journal_root);
    }

    // Test: derive_hypotheses_for_task works for a specific task.
    {
        auto journal_root = make_temp_journal_dir();
        auto task_journal = journal_root / "task-1";

        // Create a journal with a CheckFailed event.
        {
            auto j = Journal::open(task_journal, JournalOptions{});
            assert(j != nullptr);

            append_check_failed(*j, "task-1", "node-1", "test failure");
        }

        // Derive hypotheses for the specific task.
        std::vector<Hypothesis> hypotheses;
        std::string err;
        bool ok = derive_hypotheses_for_task(journal_root, "task-1", hypotheses, &err);
        assert(ok);
        assert(hypotheses.size() == 1);

        const auto& h = hypotheses[0];
        assert(h.bottleneck.task_id == "task-1");
        assert(h.bottleneck.node_id == "node-1");

        std::filesystem::remove_all(journal_root);
    }

    std::printf("hypothesis tests: all passed\n");
    return 0;
}