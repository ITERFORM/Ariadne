#pragma once
// dd/learn/task_detector.hpp — W17 (Phase 4): task-level detection.
//
// The existing detectors (FixedAfterFailure, LongSuccess, Pinned) work on
// Episodes built from router events. Task-verified outcomes from the execution
// fabric are a different signal: recurring criterion failures or recurring
// verified-success patterns. This detector queries the ledger's Stats for
// task-verified outcome patterns and creates a Detection when it finds one.

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "dd/learn/detector.hpp"
#include "dd/learn/ledger.hpp"

namespace dd {
namespace learn {

// A task-level detector: looks for recurring task-verified outcome patterns in
// the ledger. When it finds a pattern (e.g. the same criterion failing
// repeatedly, or the same task shape succeeding repeatedly), it creates a
// Detection with a task-level signature.
class TaskPatternDetector final : public Detector {
public:
    explicit TaskPatternDetector(const Ledger* ledger, int min_occurrences = 2)
        : ledger_(ledger), min_occurrences_(min_occurrences) {}

    const char* name() const override { return "task_pattern"; }
    std::optional<Detection> detect(const Episode& window) const override;

private:
    const Ledger* ledger_;
    int min_occurrences_;
};

}  // namespace learn
}  // namespace dd