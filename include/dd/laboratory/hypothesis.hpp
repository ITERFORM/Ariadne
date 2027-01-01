#pragma once
// dd::laboratory::hypothesis — derive falsifiable hypotheses from journaled
// bottlenecks (W17 Phase 5).
//
// The execution journal records every failure: CheckFailed, NodeFailed,
// TaskTerminal. A hypothesis is derived from a recurring pattern in those
// records, citing the event sequence number that proves the bottleneck. The
// hypothesis is falsifiable: it states a measurable improvement metric (e.g.,
// "reduce wall time by 20%") that a candidate experiment must achieve to be
// promoted.
//
// The derivation is pure: it reads the journal bytes, folds them into
// bottleneck patterns, and returns hypotheses. Nothing here trusts in-process
// state; the journal is the source of truth.

#include <cstdint>
#include <string>
#include <vector>

#include "dd/execution/journal.hpp"

namespace dd::laboratory {

// A bottleneck pattern derived from the journal.
struct Bottleneck {
    std::string task_id;              // the task that failed
    std::string node_id;              // the node that failed (empty for task-level)
    std::uint64_t seq;                // the journal event seq proving the bottleneck
    dd::execution::EventType type;    // CheckFailed, NodeFailed, or TaskTerminal
    std::string reason;               // the failure reason from the journal payload
    int occurrence_count = 1;         // how many times this pattern appears
};

// A falsifiable hypothesis derived from a bottleneck.
struct Hypothesis {
    std::string exp_id;               // the experiment id this hypothesis proposes
    std::string claim;                // the falsifiable claim, one sentence
    std::string metric;               // the measurable improvement metric
    Bottleneck bottleneck;            // the bottleneck this hypothesis addresses
};

// Derives hypotheses from the execution journal. Reads the journal, folds
// failures into bottleneck patterns, and returns one hypothesis per distinct
// bottleneck. Each hypothesis cites the journaled bottleneck (event seq) and
// states a measurable improvement metric. Returns false on journal read
// failure; an empty journal is not an error (returns true with no hypotheses).
bool derive_hypotheses(const std::filesystem::path& journal_root,
                       std::vector<Hypothesis>& out,
                       std::string* err);

// Derives hypotheses for a specific task. Reads the task's journal, folds
// failures into bottleneck patterns, and returns one hypothesis per distinct
// bottleneck. Each hypothesis cites the journaled bottleneck (event seq) and
// states a measurable improvement metric.
bool derive_hypotheses_for_task(const std::filesystem::path& journal_root,
                                 const std::string& task_id,
                                 std::vector<Hypothesis>& out,
                                 std::string* err);

// Publish evidence-backed experiments, idempotently per source pattern.
bool publish_hypotheses(const std::filesystem::path& execution_root,
                        const std::filesystem::path& laboratory_root,
                        const std::string& task_id, std::string* err);

}  // namespace dd::laboratory