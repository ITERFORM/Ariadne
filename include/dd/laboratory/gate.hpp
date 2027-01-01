#pragma once
// dd::laboratory::gate — the scorecard comparison and the approval gate
// (masterplan W11).
//
// compare_candidate is pure: it folds the experiment's journal, compares each
// captured outcome against its corpus baseline with the telemetry comparator,
// and returns the verdict. approval_gate adds the two writes the masterplan
// requires: the scorecard record (the fold's verdict, journaled) and the
// promotion decision (the commit gate's verdict, journaled with the evidence
// it ran on). Nothing is promoted without the approval gate.

#include <string>
#include <vector>

#include "dd/execution/journal.hpp"
#include "dd/laboratory/runner.hpp"

namespace dd::laboratory {

struct GateResult {
    bool promote_ok = false;
    bool rollback_required = false;              // true only when the approval gate passed
    std::string verdict;                  // "within" | "exceeded" | "no data" | "incomplete"
    std::vector<std::string> evidence;    // per-benchmark comparison lines
};

// Pure comparison. Folds the experiment's journal, then for every corpus
// benchmark compares the captured outcome (wall time, captured bytes) against
// the baseline with compare_baseline. The verdict is:
//   "incomplete" — some benchmark has no recorded outcome;
//   "exceeded"   — any benchmark exceeded its baseline (ratio above exceed_ratio);
//   "no data"    — any benchmark's baseline has no samples;
//   "within"     — every benchmark has an outcome and is within its baseline.
// CPU time is not measured by the supervisor's shell, so the cpu dimension of
// the baseline is unused; wall time and result size are the measured metrics.
GateResult compare_candidate(const std::filesystem::path& journal_root,
                             const std::string& exp_id,
                             const Corpus& corpus,
                             std::string* err);

// The approval gate: compares, journals ScorecardComputed, and — only when
// the verdict is "within" — runs the corpus's acceptance checks through the
// commit gate and journals the decision (PromotionDecided) with the evidence.
// promote_ok requires passed checks and explicit approval. The caller acts on
// rollback_required after releasing the experiment journal.
GateResult approval_gate(dd::execution::Journal& journal,
                         const std::string& exp_id,
                         const Corpus& corpus,
                         std::string* err,
                         bool operator_approved = false);

}  // namespace dd::laboratory
