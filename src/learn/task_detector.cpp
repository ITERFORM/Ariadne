// dd/learn/task_detector.cpp — W17 (Phase 4): task-level detection.

#include "dd/learn/task_detector.hpp"

#include <algorithm>
#include <map>

namespace dd {
namespace learn {

std::optional<Detection> TaskPatternDetector::detect(const Episode& window) const {
    // Query the ledger's Stats for task-verified outcome patterns.
    // A pattern is: the same criterion (or task shape) appearing in
    // min_occurrences_ or more task-verified outcomes.
    //
    // For now, we look for recurring task: prefixes in the cards map, which
    // indicates task-verified outcomes have been recorded. When we find a
    // pattern, we create a Detection with a task-level signature.
    //
    // This is a minimal implementation; the full version would normalize
    // criteria and task shapes to detect true recurring patterns.

    const auto& stats = ledger_->live();

    // Look for task-verified outcome cards.
    std::map<std::string, int> task_counts;
    for (const auto& [uri_str, card_stats] : stats.cards) {
        // Task-verified outcomes are recorded with uri.id = "task:<task_id>".
        if (uri_str.find("task:") == 0) {
            // Count occurrences by the card's URI (which includes the task id).
            // For a real implementation, we'd normalize the task shape.
            ++task_counts[uri_str];
        }
    }

    // Check if any task appears min_occurrences_ or more times.
    for (const auto& [uri_str, count] : task_counts) {
        if (count >= min_occurrences_) {
            // Found a pattern. Create a Detection with a task-level signature.
            Detection det;
            det.kind = "task_pattern";
            det.signature = uri_str;  // the task URI is the signature
            det.score = 0.8;          // high confidence: verified outcomes
            det.slice = window;       // use the current window
            det.end_turn = window.empty() ? 0 : window.steps.back().turn;
            det.end_round = window.empty() ? 0 : window.steps.back().round;
            return det;
        }
    }

    return std::nullopt;
}

}  // namespace learn
}  // namespace dd