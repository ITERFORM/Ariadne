#pragma once
// dd::laboratory::runner — the candidate worktree lifecycle and the scoped
// corpus runner (masterplan W11).
//
// The candidate lives in a git worktree under the home state, never in the
// repository tree: the worktree directory is outside the repo, and the
// journal lives outside both. Commands run through the supervisor's shell
// (run_shell): the same denylist, timeout and output caps every tool command
// gets, so a candidate cannot escape the policy the harness enforces. Every
// outcome is a journal record (records.cpp); nothing here trusts in-process
// state.

#include <cstdint>
#include <string>
#include <vector>

#include "dd/execution/telemetry.hpp"
#include "dd/laboratory/records.hpp"

namespace dd::laboratory {

struct BenchmarkSpec {
    std::string name;
    std::string command;
    dd::execution::ResourceBaseline baseline;  // the reference the candidate is judged against
};

struct Corpus {
    std::vector<BenchmarkSpec> benchmarks;
    std::vector<std::string> acceptance_checks;  // commit-gate checks for promotion (run in the main repo)
    double exceed_ratio = 2.0;                   // ratio above which a metric counts as exceeded
};

// Parses corpus JSON (the shape tests/fixtures/laboratory/corpus.json has).
// Strict: a missing or malformed field is an error, never a default.
bool load_corpus(const std::string& json_text, Corpus& out, std::string* err);

struct ShellOutcome {
    bool refused = false;   // the supervisor's shell policy refused the command
    bool ok = false;        // exit code 0 and not refused
    long exit_code = 0;
    double wall_ms = 0.0;   // measured wall time of the run (monotonic, around the call)
    std::string output;     // captured stdout, bounded by the supervisor's output cap
    std::uint64_t total_bytes = 0;  // the true result size the supervisor saw
};

// Runs one command with `cd '<dir>' && <command>` through run_shell, under
// the default shell policy, with a bounded timeout and output cap.
ShellOutcome run_scoped(const std::string& dir, const std::string& command, long timeout_ms);

struct CandidateRun {
    std::string exp_id;
    std::vector<CommandOutcomeRecord> outcomes;  // one per corpus benchmark, in corpus order
    bool all_ok = false;                          // every command exited 0
};

// The lifecycle. Each step journals its own record; each returns false with
// err on failure. start_candidate cuts a detached worktree at git_ref under
// worktrees_root/<exp_id>; run_benchmarks executes the corpus inside it,
// captures each result as a lab artifact, and journals CandidateFinished;
// remove_candidate force-removes the worktree and journals RollbackPerformed.
class WorktreeRunner {
public:
    WorktreeRunner(std::filesystem::path journal_root,
                   std::filesystem::path worktrees_root,
                   std::string repo_root)
        : journal_root_(std::move(journal_root)),
          worktrees_root_(std::move(worktrees_root)),
          repo_root_(std::move(repo_root)) {}

    bool start_candidate(const std::string& exp_id, const std::string& git_ref, std::string* err);
    bool run_benchmarks(const std::string& exp_id, const Corpus& corpus, CandidateRun& out, std::string* err);
    bool remove_candidate(const std::string& exp_id, std::string* err);

    std::string worktree_dir(const std::string& exp_id) const {
        return (worktrees_root_ / exp_id).string();
    }

private:
    std::filesystem::path journal_root_;
    std::filesystem::path worktrees_root_;
    std::string repo_root_;
    bool git(const std::string& args, std::string* out, std::string* err);
};

}  // namespace dd::laboratory
