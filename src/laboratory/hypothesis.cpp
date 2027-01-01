// dd::laboratory::hypothesis — derive falsifiable hypotheses from journaled
// bottlenecks (W17 Phase 5).

#include "dd/laboratory/hypothesis.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <set>

#include "dd/core/json.hpp"

namespace dd::laboratory {

namespace {

// A bottleneck key: task_id + node_id. Two failures with the same key are the
// same bottleneck pattern.
struct BottleneckKey {
    std::string task_id;
    std::string node_id;

    bool operator<(const BottleneckKey& other) const {
        if (task_id != other.task_id) return task_id < other.task_id;
        return node_id < other.node_id;
    }
};

// Extracts the failure reason from a journal event's payload.
std::string extract_reason(const dd::execution::JournalEvent& ev) {
    // CheckFailed: payload has "check" and "reason" fields.
    // NodeFailed: payload has "reason" field.
    // TaskTerminal: payload has "state" and optionally "reason".
    const dd::core::Json* reason = dd::core::json_get(ev.payload, "reason");
    if (reason && reason->type == dd::core::Json::Str) {
        return reason->str;
    }
    // Fallback: use the event type name.
    return dd::execution::event_type_name(ev.type);
}

// Derives a measurable improvement metric from a bottleneck.
std::string derive_metric(const Bottleneck& /*bottleneck*/) {
    // The metric is a measurable improvement: reduce wall time, reduce failures,
    // or improve verification pass rate. The exact metric depends on the bottleneck
    // type, but for now we use a generic metric.
    // In a real implementation, this would be more sophisticated, analyzing the
    // failure pattern and proposing a specific metric.
    return "reduce wall time by 20%";
}

// Derives a falsifiable claim from a bottleneck.
std::string derive_claim(const Bottleneck& bottleneck) {
    // The claim is a falsifiable statement: "A candidate that [does X] will
    // [achieve metric]". The exact claim depends on the bottleneck, but for now
    // we use a generic claim.
    // In a real implementation, this would be more sophisticated, analyzing the
    // failure pattern and proposing a specific architectural change.
    return "A candidate that optimizes the failing node will " + derive_metric(bottleneck);
}

}  // namespace

bool derive_hypotheses(const std::filesystem::path& journal_root,
                       std::vector<Hypothesis>& out,
                       std::string* err) {
    out.clear();
    if (err) err->clear();

    // Scan journal_root for task journal directories.
    std::error_code ec;
    if (!std::filesystem::exists(journal_root, ec) || ec) {
        // No journal root is not an error: no hypotheses.
        return true;
    }

    // Fold failures into bottleneck patterns.
    std::map<BottleneckKey, Bottleneck> bottlenecks;

    for (const auto& entry : std::filesystem::directory_iterator(journal_root, ec)) {
        if (ec) break;
        if (!entry.is_directory()) continue;

        // Replay this task's journal.
        auto replay_fn = [&bottlenecks](const dd::execution::JournalEvent& ev) {
            // Only care about failure events.
            if (ev.type == dd::execution::EventType::CheckFailed) {
                // CheckFailed is always a bottleneck.
            } else if (ev.type == dd::execution::EventType::NodeFailed) {
                // NodeFailed is always a bottleneck.
            } else if (ev.type == dd::execution::EventType::TaskTerminal) {
                // TaskTerminal is only a bottleneck if the state is not "Succeeded".
                const dd::core::Json* state = dd::core::json_get(ev.payload, "state");
                if (state && state->type == dd::core::Json::Str && state->str == "Succeeded") {
                    return;  // Not a bottleneck.
                }
            } else {
                return;
            }

            BottleneckKey key{ev.task_id, ev.node_id};
            auto it = bottlenecks.find(key);
            if (it == bottlenecks.end()) {
                // New bottleneck.
                Bottleneck b;
                b.task_id = ev.task_id;
                b.node_id = ev.node_id;
                b.seq = ev.seq;
                b.type = ev.type;
                b.reason = extract_reason(ev);
                b.occurrence_count = 1;
                bottlenecks[key] = b;
            } else {
                // Existing bottleneck: increment count, update seq to the latest.
                it->second.occurrence_count++;
                it->second.seq = ev.seq;  // Use the latest seq.
            }
        };

        dd::execution::Journal::replay(entry.path(), replay_fn);
    }

    // Convert bottlenecks to hypotheses.
    for (const auto& [key, bottleneck] : bottlenecks) {
        Hypothesis h;
        h.exp_id = "exp-" + std::to_string(out.size() + 1);  // Placeholder; real exp_id is assigned by the lab.
        h.claim = derive_claim(bottleneck);
        h.metric = derive_metric(bottleneck);
        h.bottleneck = bottleneck;
        out.push_back(h);
    }

    return true;
}

bool derive_hypotheses_for_task(const std::filesystem::path& journal_root,
                                 const std::string& task_id,
                                 std::vector<Hypothesis>& out,
                                 std::string* err) {
    out.clear();
    if (err) err->clear();

    // Find the task's journal directory.
    std::filesystem::path task_journal = journal_root / task_id;
    std::error_code ec;
    if (!std::filesystem::exists(task_journal, ec) || ec) {
        // No journal for this task is not an error: no hypotheses.
        return true;
    }

    // Fold failures into bottleneck patterns.
    std::map<BottleneckKey, Bottleneck> bottlenecks;

    auto replay_fn = [&bottlenecks](const dd::execution::JournalEvent& ev) {
        // Only care about failure events.
        if (ev.type == dd::execution::EventType::CheckFailed) {
            // CheckFailed is always a bottleneck.
        } else if (ev.type == dd::execution::EventType::NodeFailed) {
            // NodeFailed is always a bottleneck.
        } else if (ev.type == dd::execution::EventType::TaskTerminal) {
            // TaskTerminal is only a bottleneck if the state is not "Succeeded".
            const dd::core::Json* state = dd::core::json_get(ev.payload, "state");
            if (state && state->type == dd::core::Json::Str && state->str == "Succeeded") {
                return;  // Not a bottleneck.
            }
        } else {
            return;
        }

        BottleneckKey key{ev.task_id, ev.node_id};
        auto it = bottlenecks.find(key);
        if (it == bottlenecks.end()) {
            // New bottleneck.
            Bottleneck b;
            b.task_id = ev.task_id;
            b.node_id = ev.node_id;
            b.seq = ev.seq;
            b.type = ev.type;
            b.reason = extract_reason(ev);
            b.occurrence_count = 1;
            bottlenecks[key] = b;
        } else {
            // Existing bottleneck: increment count, update seq to the latest.
            it->second.occurrence_count++;
            it->second.seq = ev.seq;  // Use the latest seq.
        }
    };

    dd::execution::Journal::replay(task_journal, replay_fn);

    // Convert bottlenecks to hypotheses.
    for (const auto& [key, bottleneck] : bottlenecks) {
        Hypothesis h;
        h.exp_id = "exp-" + std::to_string(out.size() + 1);  // Placeholder.
        h.claim = derive_claim(bottleneck);
        h.metric = derive_metric(bottleneck);
        h.bottleneck = bottleneck;
        out.push_back(h);
    }

    return true;
}

}  // namespace dd::laboratory