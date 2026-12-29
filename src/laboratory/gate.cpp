#include "dd/laboratory/gate.hpp"

#include <cstdio>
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
        if (bench.baseline.samples == 0) {
            any_nodata = true;
            res.evidence.push_back(bench.name + ": baseline has no samples");
            continue;
        }
        // CPU time is not measured by the supervisor's shell, so the cpu
        // dimension of the baseline is unused; wall time and result size are
        // the measured metrics.
        auto cmp = dd::execution::compare_baseline(bench.baseline, found->wall_ms, 0.0,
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
                         std::string* err) {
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

    bool promote = (res.verdict == "within");
    std::vector<std::string> gate_evidence = res.evidence;
    std::string why;
    if (promote) {
        // The commit gate runs the corpus's acceptance checks in the main
        // repo — independent evidence, the same adapters W8 built. An empty
        // check list passes vacuously: the scorecard alone grounds the verdict.
        std::vector<std::string> checks_ev;
        if (!dd::execution::commit_gate(corpus.acceptance_checks, checks_ev)) {
            promote = false;
            why = "acceptance checks failed";
        }
        for (const auto& e : checks_ev) gate_evidence.push_back(e);
    } else {
        why = "scorecard verdict: " + res.verdict;
    }

    PromotionDecidedRecord pd;
    pd.exp_id = exp_id;
    pd.promote = promote;
    pd.evidence = gate_evidence;
    pd.why = why;
    if (!record_promotion_decided(journal, exp_id, pd, err)) {
        res.promote_ok = false;
        return res;
    }
    res.promote_ok = promote;
    return res;
}

}  // namespace dd::laboratory
