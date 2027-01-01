// tests/laboratory_test.cpp — W11: the architectural evolution laboratory.
//
// The gate this file pins (masterplan W11):
//   * every step of the lifecycle is a journal record: hypothesis, candidate
//     start, candidate outcomes, scorecard, promotion decision, rollback;
//   * the scorecard is a pure fold over the journal bytes — folding the same
//     directory twice yields the same history, and an unknown experiment folds
//     to the zero history, not an error;
//   * experiment ids are never reused, so two experiments cannot share a
//     journal directory;
//   * the corpus parser is strict: a missing or malformed field is an error,
//     never a default;
//   * a candidate runs through the same shell guard a tool command gets: a
//     denied command is refused, not failed;
//   * the candidate worktree lives outside the repo and outside the journal;
//     captured outputs go to the artifact store and the record carries only
//     their hash;
//   * promotion is grounded: nothing is approved unless the fold says "within"
//     and the corpus's acceptance checks pass, and the decision — with the
//     evidence it ran on — is journaled;
//   * rollback removes the worktree and journals it.
#include "dd/laboratory/gate.hpp"
#include "dd/laboratory/records.hpp"
#include "dd/laboratory/runner.hpp"
#include "dd/execution/sandbox.hpp"
#include "dd/execution/artifact.hpp"
#include "dd/execution/journal.hpp"
#include "dd/tools/shell.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include <unistd.h>

using namespace dd::laboratory;
using dd::execution::ArtifactStore;
using dd::execution::Journal;
namespace fs = std::filesystem;

static int failures = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            ++failures;                                                       \
            std::cerr << "FAIL: " #cond " (line " << __LINE__ << ")\n";      \
        }                                                                     \
    } while (0)

// ---- scratch: under $DD_TEST_TMP, one root per process, gone at exit ----

static const std::string& tmp_root() {
    static const std::string s = [] {
        const char* e = std::getenv("DD_TEST_TMP");
        // Absolute: candidate commands run under `cd <dir> && ...`, so a
        // relative scratch root would resolve against the command's cwd, not
        // this process's — the worktree would land somewhere else entirely.
        fs::path p = e && *e ? e : "build/tmp";
        p = fs::absolute(p);
        return (p / ("lab-" + std::to_string(::getpid()))).string();
    }();
    return s;
}

static int g_seq = 0;
static std::string fresh_dir(const char* name) {
    const auto p = fs::path(tmp_root()) / (std::string(name) + "-" + std::to_string(++g_seq));
    std::error_code ec;
    fs::create_directories(p, ec);
    return p.string();
}

static struct TmpCleanup {
    std::string dir = tmp_root();
    ~TmpCleanup() {
        try {
            std::error_code ec;
            fs::remove_all(fs::path(dir), ec);
        } catch (...) {}
    }
} g_tmp_cleanup;

// ---- corpus loading ----

static std::string fixture_corpus() {
    std::ifstream f("tests/fixtures/laboratory/corpus.json");
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static void test_load_corpus_valid() {
    Corpus c;
    std::string err;
    CHECK(load_corpus(fixture_corpus(), c, &err));
    CHECK(c.benchmarks.size() == 1);
    CHECK(c.benchmarks[0].name == "liveness");
    CHECK(c.benchmarks[0].baseline.samples == 3);
    CHECK(c.benchmarks[0].baseline.p95_wall_ms == 5000.0);
    CHECK(c.acceptance_checks.empty());
    CHECK(c.exceed_ratio == 2.0);

    // Full shape: checks + custom ratio.
    const std::string full = R"({
      "benchmarks": [
        {"name": "b1", "command": "true",
         "baseline": {"wall_ms": 100, "cpu_ms": 50, "bytes": 10, "samples": 5}}
      ],
      "acceptance_checks": ["invariant:command_succeeds:true"],
      "exceed_ratio": 3.5
    })";
    Corpus c2;
    CHECK(load_corpus(full, c2, &err));
    CHECK(c2.benchmarks[0].baseline.mean_cpu_ms == 50.0);
    CHECK(c2.benchmarks[0].baseline.mean_result_bytes == 10.0);
    CHECK(c2.acceptance_checks.size() == 1);
    CHECK(c2.exceed_ratio == 3.5);
}

static void test_load_corpus_strict() {
    Corpus c;
    std::string err;
    auto bad = [&](const std::string& text) {
        err.clear();
        CHECK(!load_corpus(text, c, &err));
        CHECK(!err.empty());
    };
    bad("not json at all");
    bad("[1,2,3]");
    bad("{}");
    bad(R"({"benchmarks": []})");
    bad(R"({"benchmarks": [{"command": "true", "baseline": {"wall_ms": 1, "samples": 1}}]})");       // no name
    bad(R"({"benchmarks": [{"name": "", "command": "true", "baseline": {"wall_ms": 1, "samples": 1}}]})");  // empty name
    bad(R"({"benchmarks": [{"name": "b", "baseline": {"wall_ms": 1, "samples": 1}}]})");               // no command
    bad(R"({"benchmarks": [{"name": "b", "command": "true"}]})");                                      // no baseline
    bad(R"({"benchmarks": [{"name": "b", "command": "true", "baseline": {"samples": 1}}]})");          // no wall_ms
    bad(R"({"benchmarks": [{"name": "b", "command": "true", "baseline": {"wall_ms": 0, "samples": 1}}]})");  // wall 0
    bad(R"({"benchmarks": [{"name": "b", "command": "true", "baseline": {"wall_ms": 1}}]})");          // no samples
    bad(R"({"benchmarks": [{"name": "b", "command": "true", "baseline": {"wall_ms": 1, "samples": 0}}]})");  // 0 samples
    bad(R"({"benchmarks": [{"name": "b", "command": "true", "baseline": {"wall_ms": 1, "samples": 1}}], "acceptance_checks": [1]})");
    bad(R"({"benchmarks": [{"name": "b", "command": "true", "baseline": {"wall_ms": 1, "samples": 1}}], "exceed_ratio": 0})");
}

// ---- records and the fold ----

static void test_records_roundtrip() {
    const std::string root = fresh_dir("rt");
    std::string err;
    auto j = open_experiment_journal(root, "exp-1", &err);
    CHECK(j != nullptr);
    if (!j) return;

    ExperimentProposedRecord ep;
    ep.hypothesis = "halving the tape window halves recall latency";
    ep.metric = "p95 recall latency over the replay corpus";
    CHECK(record_experiment_proposed(*j, "exp-1", ep, &err));

    CandidateStartedRecord cs;
    cs.worktree = "/home/x/lab/wt/exp-1";
    cs.git_ref = "HEAD~1";
    CHECK(record_candidate_started(*j, "exp-1", cs, &err));

    CandidateFinishedRecord cf;
    cf.exp_id = "exp-1";
    CommandOutcomeRecord o1;
    o1.name = "b1";
    o1.ok = true;
    o1.exit_code = 0;
    o1.wall_ms = 12.5;
    o1.bytes = 4096;
    o1.artifact_id = "abc123";
    CommandOutcomeRecord o2;
    o2.name = "b2";
    o2.ok = false;
    o2.exit_code = 3;
    o2.refused = true;
    cf.outcomes = {o1, o2};
    CHECK(record_candidate_finished(*j, "exp-1", cf, &err));

    ScorecardComputedRecord sc;
    sc.exp_id = "exp-1";
    sc.verdict = "exceeded";
    sc.evidence = {"b1: wall_ratio=0.125 -> within", "b2: command failed"};
    CHECK(record_scorecard_computed(*j, "exp-1", sc, &err));

    PromotionDecidedRecord pd;
    pd.exp_id = "exp-1";
    pd.promote = false;
    pd.evidence = sc.evidence;
    pd.why = "scorecard verdict: exceeded";
    CHECK(record_promotion_decided(*j, "exp-1", pd, &err));

    RollbackPerformedRecord rb;
    rb.exp_id = "exp-1";
    rb.worktree = cs.worktree;
    CHECK(record_rollback_performed(*j, "exp-1", rb, &err));

    ExperimentHistory h;
    CHECK(fold_experiment(root, "exp-1", h, &err));
    CHECK(err.empty());
    CHECK(h.exp_id == "exp-1");
    CHECK(h.records == 6);
    CHECK(h.experiments_seen == 1);
    CHECK(h.hypothesis == ep.hypothesis);
    CHECK(h.metric == ep.metric);
    CHECK(h.started && h.worktree == cs.worktree && h.git_ref == "HEAD~1");
    CHECK(h.finished);
    CHECK(h.outcomes.size() == 2);
    CHECK(h.outcomes[0].name == "b1" && h.outcomes[0].ok && h.outcomes[0].exit_code == 0);
    CHECK(h.outcomes[0].wall_ms == 12.5 && h.outcomes[0].bytes == 4096 && h.outcomes[0].artifact_id == "abc123");
    CHECK(h.outcomes[1].name == "b2" && !h.outcomes[1].ok && h.outcomes[1].refused && h.outcomes[1].exit_code == 3);
    CHECK(h.scored && h.scorecard_verdict == "exceeded" && h.scorecard_evidence.size() == 2);
    CHECK(h.promotion_decided && !h.promoted && h.promotion_why == "scorecard verdict: exceeded");
    CHECK(h.rolled_back);

    // The fold is a pure function of the bytes: the same directory folded
    // again yields the same history.
    ExperimentHistory h2;
    CHECK(fold_experiment(root, "exp-1", h2, &err));
    CHECK(h2.records == h.records);
    CHECK(h2.scorecard_verdict == h.scorecard_verdict);
    CHECK(h2.outcomes.size() == h.outcomes.size());
}

static void test_fold_unknown_experiment() {
    const std::string root = fresh_dir("unk");
    ExperimentHistory h;
    std::string err;
    CHECK(fold_experiment(root, "exp-404", h, &err));  // missing dir: not an error
    CHECK(err.empty());
    CHECK(h.records == 0);
    CHECK(!h.started && !h.finished && !h.scored && !h.promotion_decided && !h.rolled_back);
    CHECK(h.outcomes.empty());
}

static void test_next_experiment_id() {
    const std::string root = fresh_dir("ids");
    CHECK(next_experiment_id(root) == "exp-1");           // empty root
    std::string err;
    auto j = open_experiment_journal(root, "exp-1", &err);
    CHECK(j != nullptr);
    CHECK(next_experiment_id(root) == "exp-2");           // ids never reused
    // A directory that is not an experiment is ignored; a higher number wins.
    std::error_code ec;
    fs::create_directories(fs::path(root) / "exp-7", ec);
    fs::create_directories(fs::path(root) / "not-an-experiment", ec);
    { std::ofstream f(root + "/exp-abc"); f << "x\n"; }  // a file, not a directory
    CHECK(next_experiment_id(root) == "exp-8");
}

// ---- the comparison and the gate ----

static Corpus make_corpus(double wall, std::uint64_t samples) {
    Corpus c;
    BenchmarkSpec b;
    b.name = "b1";
    b.command = "true";
    b.baseline.p95_wall_ms = wall;
    b.baseline.samples = samples;
    c.benchmarks.push_back(b);
    c.exceed_ratio = 2.0;
    return c;
}

static std::string journal_with_outcome(const std::string& root, const std::string& exp,
                                        double wall_ms, bool ok) {
    std::string err;
    auto j = open_experiment_journal(root, exp, &err);
    CHECK(j != nullptr);
    if (!j) return root;
    CandidateFinishedRecord cf;
    cf.exp_id = exp;
    CommandOutcomeRecord o;
    o.name = "b1";
    o.ok = ok;
    o.exit_code = ok ? 0 : 1;
    o.wall_ms = wall_ms;
    o.bytes = 10;
    cf.outcomes = {o};
    CHECK(record_candidate_finished(*j, exp, cf, &err));
    return root;
}

static void test_compare_verdicts() {
    // within: observed wall far below the baseline p95.
    {
        const std::string root = journal_with_outcome(fresh_dir("cmp-w"), "exp-1", 10.0, true);
        auto g = compare_candidate(root, "exp-1", make_corpus(100.0, 3), nullptr);
        CHECK(g.verdict == "within");
        CHECK(!g.evidence.empty());
    }
    // exceeded: observed wall 5x the baseline, ratio above 2.0.
    {
        const std::string root = journal_with_outcome(fresh_dir("cmp-e"), "exp-1", 500.0, true);
        auto g = compare_candidate(root, "exp-1", make_corpus(100.0, 3), nullptr);
        CHECK(g.verdict == "exceeded");
    }
    // a failed command can never be promoted, whatever the timings say.
    {
        const std::string root = journal_with_outcome(fresh_dir("cmp-f"), "exp-1", 1.0, false);
        auto g = compare_candidate(root, "exp-1", make_corpus(100.0, 3), nullptr);
        CHECK(g.verdict == "exceeded");
    }
    // incomplete: the corpus names a benchmark the journal never recorded.
    {
        const std::string root = journal_with_outcome(fresh_dir("cmp-i"), "exp-1", 10.0, true);
        Corpus c = make_corpus(100.0, 3);
        BenchmarkSpec b2;
        b2.name = "b2";
        b2.command = "true";
        b2.baseline.p95_wall_ms = 100.0;
        b2.baseline.samples = 3;
        c.benchmarks.push_back(b2);
        auto g = compare_candidate(root, "exp-1", c, nullptr);
        CHECK(g.verdict == "incomplete");
    }
    // no data: the baseline has no samples behind it.
    {
        const std::string root = journal_with_outcome(fresh_dir("cmp-n"), "exp-1", 10.0, true);
        auto g = compare_candidate(root, "exp-1", make_corpus(100.0, 0), nullptr);
        CHECK(g.verdict == "no data");
    }
    // unknown experiment: nothing recorded, nothing to judge.
    {
        auto g = compare_candidate(fresh_dir("cmp-u"), "exp-9", make_corpus(100.0, 3), nullptr);
        CHECK(g.verdict == "incomplete");
    }
}

static void test_approval_gate() {
    // A passing paired scorecard still needs separate explicit approval.
    {
        const std::string root = fresh_dir("gate-ok");
        const auto candidate = fresh_dir("gate-candidate");
        std::string err;
        auto j = open_experiment_journal(root, "exp-1", &err);
        CHECK(j != nullptr);
        if (!j) return;
        const Corpus corpus = make_corpus(100.0, 3);
        CHECK(record_candidate_started(*j, "exp-1", {candidate, "HEAD", "commit"}, &err));
        CommandOutcomeRecord observed;
        observed.name = "b1";
        observed.ok = true;
        observed.wall_ms = 10.0;
        CandidateFinishedRecord paired{"exp-1", {observed}, {observed}, corpus_digest(corpus)};
        CHECK(record_candidate_finished(*j, "exp-1", paired, &err));
        const auto held = approval_gate(*j, "exp-1", corpus, &err);
        CHECK(held.verdict == "within");
        CHECK(!held.promote_ok);
        const auto approved = approval_gate(*j, "exp-1", corpus, &err, true);
        CHECK(approved.promote_ok);
        ExperimentHistory h;
        CHECK(fold_experiment(root, "exp-1", h, &err));
        CHECK(h.promotion_decided && h.promoted);
    }
    // Refused without a matching paired measurement, even when an older scorecard is within.
    {
        const std::string root = journal_with_outcome(fresh_dir("gate-bad"), "exp-1", 10.0, true);
        std::string err;
        auto j = open_experiment_journal(root, "exp-1", &err);
        CHECK(j != nullptr);
        if (!j) return;
        Corpus c = make_corpus(100.0, 3);
        c.acceptance_checks = {"invariant:file_exists:/definitely/not/here-xyz"};
        auto g = approval_gate(*j, "exp-1", c, &err);
        CHECK(!g.promote_ok);
        CHECK(g.verdict == "within");
        ExperimentHistory h;
        CHECK(fold_experiment(root, "exp-1", h, &err));
        CHECK(h.promotion_decided && !h.promoted &&
              h.promotion_why == "an isolated candidate and matching before/after measurements are required");
    }
    // Refused when the scorecard itself is not within: the checks never run.
    {
        const std::string root = journal_with_outcome(fresh_dir("gate-exc"), "exp-1", 500.0, true);
        std::string err;
        auto j = open_experiment_journal(root, "exp-1", &err);
        CHECK(j != nullptr);
        if (!j) return;
        Corpus c = make_corpus(100.0, 3);
        c.acceptance_checks = {"invariant:command_succeeds:true"};
        auto g = approval_gate(*j, "exp-1", c, &err);
        CHECK(!g.promote_ok);
        CHECK(g.verdict == "exceeded");
        ExperimentHistory h;
        CHECK(fold_experiment(root, "exp-1", h, &err));
        CHECK(h.promotion_decided && !h.promoted);
        CHECK(h.promotion_why.find("exceeded") != std::string::npos);
    }
}

// ---- the scoped runner ----

static void test_run_scoped() {
    const std::string dir = fresh_dir("scoped");
    // A clean run: exit 0, captured stdout, measured wall time.
    {
        auto so = run_scoped(dir, "printf hello", 5000);
        CHECK(so.ok);
        CHECK(!so.refused);
        CHECK(so.exit_code == 0);
        CHECK(so.output == "hello");
        CHECK(so.total_bytes == 5);
        CHECK(so.wall_ms > 0.0);
    }
    // A failing command: the exit code is the command's, not the runner's.
    {
        auto so = run_scoped(dir, "exit 3", 5000);
        CHECK(!so.ok);
        CHECK(!so.refused);
        CHECK(so.exit_code == 3);
    }
    // The denylist refuses a candidate command exactly like a tool command.
    {
        auto so = run_scoped(dir, "sudo rm -rf /", 5000);
        CHECK(so.refused);
        CHECK(!so.ok);
    }
    // Empty inputs are refused, not run.
    {
        auto so = run_scoped("", "true", 5000);
        CHECK(so.refused);
        auto so2 = run_scoped(dir, "", 5000);
        CHECK(so2.refused);
    }
}

// ---- the worktree lifecycle, end to end ----

static void test_worktree_lifecycle() {
    const std::string base = fresh_dir("wt");
    const std::string repo = base + "/repo";
    const std::string journals = base + "/journals";
    const std::string worktrees = base + "/worktrees";
    std::error_code ec;
    fs::create_directories(repo, ec);
    {
        std::ofstream f(repo + "/seed.txt");
        f << "seed\n";
    }
    // A committed repo: the worktree is cut from HEAD.
    {
        auto so = run_scoped(repo,
                             "git init -q && git add -A && git -c user.email=lab@t -c user.name=lab "
                             "commit -q -m seed",
                             30000);
        CHECK(so.ok);
        if (!so.ok) {
            std::cerr << "git setup failed: " << so.output << "\n";
            return;
        }
    }

    WorktreeRunner runner(fs::path(journals), fs::path(worktrees), repo);
    std::string err;
    CHECK(runner.start_candidate("exp-lab1", "HEAD", &err));
    CHECK(err.empty());
    const std::string wt = runner.worktree_dir("exp-lab1");
    CHECK(fs::is_directory(wt));
    CHECK(fs::exists(wt + "/seed.txt"));

    Corpus c;
    BenchmarkSpec b;
    b.name = "echo";
    b.command = "printf hi";
    b.baseline.p95_wall_ms = 5000.0;
    b.baseline.samples = 1;
    c.benchmarks.push_back(b);

    CandidateRun cr;
    CHECK(runner.run_benchmarks("exp-lab1", c, cr, &err));
    CHECK(err.empty());
    const bool sandbox_available = dd::execution::probe_host_isolation().supports(dd::execution::ExecutionProfile::Sandboxed);
    CHECK(cr.all_ok == sandbox_available);
    CHECK(cr.outcomes.size() == 1);
    if (cr.outcomes.size() != 1) {
        std::cerr << "no outcome recorded — cannot continue lifecycle test\n";
        return;
    }
    CHECK(cr.outcomes[0].name == "echo");
    CHECK(cr.outcomes[0].ok == sandbox_available);
    CHECK(cr.outcomes[0].refused == !sandbox_available);
    CHECK(cr.outcomes[0].wall_ms > 0.0);
    // The captured output lives in the artifact store; the record carries the hash.
    CHECK(ArtifactStore::valid_id(cr.outcomes[0].artifact_id));

    ExperimentHistory h;
    CHECK(fold_experiment(journals, "exp-lab1", h, &err));
    CHECK(h.started && h.finished);
    CHECK(h.git_ref == "HEAD");
    CHECK(h.outcomes.size() == 1 && h.outcomes[0].name == "echo");
    CHECK(h.baseline.size() == 1 && h.baseline[0].ok == sandbox_available);
    CHECK(h.corpus_digest == corpus_digest(c));
    std::ifstream original(repo + "/seed.txt");
    CHECK(std::string((std::istreambuf_iterator<char>(original)), {}) == "seed\n");
    CHECK(h.outcomes[0].artifact_id == cr.outcomes[0].artifact_id);
    // The artifact reads back: the hash in the record is a proof of integrity.
    {
        auto store = ArtifactStore::open(fs::path(journals).parent_path() / "artifacts", &err);
        CHECK(store != nullptr);
        if (store) {
            std::string got;
            CHECK(store->get(cr.outcomes[0].artifact_id, got));
            if (sandbox_available) CHECK(got == "hi");
            else CHECK(!got.empty());
        }
    }

    // Rollback: the worktree is gone, the journal says so.
    CHECK(runner.remove_candidate("exp-lab1", &err));
    CHECK(!fs::exists(wt));
    CHECK(fold_experiment(journals, "exp-lab1", h, &err));
    CHECK(h.rolled_back);
    CHECK(h.finished);  // the evidence survives the rollback — append-only
}

int main() {
    test_load_corpus_valid();
    test_load_corpus_strict();
    test_records_roundtrip();
    test_fold_unknown_experiment();
    test_next_experiment_id();
    test_compare_verdicts();
    test_approval_gate();
    test_run_scoped();
    test_worktree_lifecycle();
    if (failures) {
        std::cerr << "laboratory tests: " << failures << " failure(s)\n";
        return 1;
    }
    std::printf("laboratory tests: all passed\n");
    return 0;
}
