#include "dd/laboratory/gate.hpp"

#include <cstdio>
#include <algorithm>
#include <string>
#include <vector>

#include "dd/execution/telemetry.hpp"
#include "dd/execution/verifier.hpp"
#include "dd/laboratory/records.hpp"

namespace dd::laboratory {

namespace {

std::string fmt_ratio(double r) {
    // Three decimals: enough to tell 1.9 from 2.1 in an evidence line.
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.3f", r);
    return buf;
}

}  // namespace

GateResult compare_candidate(const std::filesystem::path& journal_root,
                             const std::string& exp_id,
                             const Corpus& corpus,
                             std::string* err) {
    GateResult res;
    ExperimentHistory h;
    if (!fold_experiment(journal_root, exp_id, h, err)) {
        // The journal cannot be read: no verdict can be grounded.
        res.verdict = "incomplete";
        return res;
    }
    if (h.rolled_back || (!h.corpus_digest.empty() && h.corpus_digest != corpus_digest(corpus))) {
        res.verdict = "incomplete";
        res.evidence.push_back("candidate was rolled back or the corpus changed since measurement");
        return res;
    }
    bool any_missing = false, any_exceeded = false, any_nodata = false;
    for (const auto& bench : corpus.benchmarks) {
        const CommandOutcomeRecord* found = nullptr;
        for (const auto& o : h.outcomes) {
            if (o.name == bench.name) {
                found = &o;
                break;
            }
        }
        if (!found) {
            any_missing = true;
            res.evidence.push_back(bench.name + ": no recorded outcome");
            continue;
        }
        if (found->refused || !found->ok) {
            // A command that was refused or failed cannot be promoted, whatever
            // the timings say.
            any_exceeded = true;
            res.evidence.push_back(bench.name + ": command failed (exit " + std::to_string(found->exit_code) +
                                   (found->refused ? ", refused" : "") + ")");
            continue;
        }
        auto baseline = bench.baseline;  // historical comparisons can still be displayed
        if (!h.corpus_digest.empty()) {
            const auto prior = std::find_if(h.baseline.begin(), h.baseline.end(),
                [&](const CommandOutcomeRecord& row) { return row.name == bench.name; });
            if (prior == h.baseline.end() || prior->refused || prior->wall_ms <= 0) {
                any_nodata = true;
                res.evidence.push_back(bench.name + ": missing or refused baseline measurement");
                continue;
            }
            if (!prior->ok) {
                res.evidence.push_back(bench.name + ": baseline failed and candidate passed");
                continue;
            }
            baseline.p95_wall_ms = prior->wall_ms;
            baseline.mean_result_bytes = static_cast<double>(prior->bytes);
            baseline.samples = 1;
        }
        if (baseline.samples == 0) {
            any_nodata = true;
            res.evidence.push_back(bench.name + ": baseline has no samples");
            continue;
        }
        // CPU time is not measured by the supervisor's shell, so the cpu
        // dimension of the baseline is unused; wall time and result size are
        // the measured metrics.
        auto cmp = dd::execution::compare_baseline(baseline, found->wall_ms, 0.0,
                                                   static_cast<double>(found->bytes), corpus.exceed_ratio);
        res.evidence.push_back(bench.name + ": wall_ratio=" + fmt_ratio(cmp.wall_ratio) +
                               " bytes_ratio=" + fmt_ratio(cmp.bytes_ratio) + " -> " + cmp.verdict);
        if (cmp.verdict == "exceeded") any_exceeded = true;
    }
    res.verdict = any_missing   ? "incomplete"
                  : any_exceeded ? "exceeded"
                  : any_nodata   ? "no data"
                                 : "within";
    return res;
}

GateResult approval_gate(dd::execution::Journal& journal,
                         const std::string& exp_id,
                         const Corpus& corpus,
                         std::string* err, bool operator_approved) {
    // The journal the caller holds is the experiment's own: open_experiment_
    // journal created it at <journal_root>/<exp_id>, so its parent is the root
    // the pure comparison folds from.
    const std::filesystem::path journal_root = journal.dir().parent_path();
    GateResult res = compare_candidate(journal_root, exp_id, corpus, err);

    // The scorecard is a journal record, not an in-process opinion: the fold's
    // verdict and its evidence lines go on the record, so a later reader can
    // re-derive the same verdict from the same bytes.
    ScorecardComputedRecord sc;
    sc.exp_id = exp_id;
    sc.verdict = res.verdict;
    sc.evidence = res.evidence;
    if (!record_scorecard_computed(journal, exp_id, sc, err)) {
        res.promote_ok = false;
        return res;
    }

    bool promote = false;
    std::vector<std::string> gate_evidence = res.evidence;
    std::string why;
    if (res.verdict != "within") {
        why = "scorecard verdict: " + res.verdict;
        res.rollback_required = res.verdict == "exceeded";
    } else {
        ExperimentHistory history;
        if (!fold_experiment(journal_root, exp_id, history, err) ||
            history.corpus_digest != corpus_digest(corpus) || !history.started ||
            !std::filesystem::is_directory(std::filesystem::symlink_status(history.worktree))) {
            why = "an isolated candidate and matching before/after measurements are required";
        } else {
            std::vector<std::string> checks_ev;
            const bool checks_passed = dd::execution::commit_gate(
                corpus.acceptance_checks, checks_ev, history.worktree, nullptr,
                dd::execution::ExecutionProfile::Sandboxed);
            promote = checks_passed && operator_approved;
            if (!checks_passed) {
                res.rollback_required = true;
                why = "acceptance checks failed";
            } else if (!operator_approved) {
                why = "explicit operator approval required";
            }
            for (const auto& e : checks_ev) gate_evidence.push_back(e);
        }
    }

    PromotionDecidedRecord pd;
    pd.exp_id = exp_id;
    pd.promote = promote;
    pd.operator_approved = operator_approved;
    pd.evidence = gate_evidence;
    pd.why = why;
    if (!record_promotion_decided(journal, exp_id, pd, err)) {
        res.promote_ok = false;
        return res;
    }
    res.promote_ok = promote;
    res.evidence = std::move(gate_evidence);
    if (!why.empty()) res.evidence.push_back(why);
    return res;
}

}  // namespace dd::laboratory
