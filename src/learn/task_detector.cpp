// dd/learn/task_detector.cpp — W17 (Phase 4): task-level detection.

#include "dd/learn/task_detector.hpp"

#include <algorithm>
#include <map>

namespace dd {
namespace learn {

std::optional<Detection> TaskPatternDetector::detect(const Episode& window) const {
    for (const auto& [signature, pattern] : ledger_->live().verified_patterns) {
        if (pattern.task_ids.size() < static_cast<std::size_t>(min_occurrences_) ||
            ledger_->live().cards.count("skill://task-" + signature)) continue;
        Detection det;
        det.kind = signature.starts_with("failure-") ? "task_failure" : "task_strategy";
        det.signature = signature;
        det.score = 0.8;
        det.facts = pattern.facts;
        det.slice = window;
        det.end_turn = window.empty() ? 0 : window.steps.back().turn;
        det.end_round = window.empty() ? 0 : window.steps.back().round;
        return det;
    }
    return std::nullopt;
}

}  // namespace learn
}  // namespace dd