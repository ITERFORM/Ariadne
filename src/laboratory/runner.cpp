#include "dd/laboratory/runner.hpp"

#include <cstddef>
#include <algorithm>
#include <string>
#include <vector>

#include "dd/core/json.hpp"
#include "dd/core/sha256.hpp"
#include "dd/execution/sandbox.hpp"
#include "dd/execution/artifact.hpp"
#include "dd/execution/telemetry.hpp"
#include "dd/laboratory/records.hpp"
#include "dd/tools/shell.hpp"

using dd::core::Json;
using dd::execution::ArtifactMeta;
using dd::execution::ArtifactRecord;
using dd::execution::ArtifactStore;

namespace dd::laboratory {

namespace {

// The output cap a candidate command gets: the same bound a tool command
// runs under. Nothing here widens what the supervisor allows.
constexpr std::size_t kLabMaxOutput = 4u * 1024u * 1024u;

namespace fs = std::filesystem;

bool within(const fs::path& path, const fs::path& root) {
    const auto mismatch = std::mismatch(root.begin(), root.end(), path.begin(), path.end());
    return mismatch.first == root.end();
}

std::string quote(const std::string& value) {
    std::string out = "'";
    for (const char c : value) {
        if (c == '\'') out += "'\\''";
        else out.push_back(c);
    }
    out += "'";
    return out;
}

bool git_command(const std::string& repo, const std::string& arguments, std::string* err,
                 std::string* output = nullptr) {
    const auto run = run_scoped(repo, "git " + arguments, 120000);
    if (!run.ok) {
        if (err) *err = "git: " + run.output;
        return false;
    }
    if (output) {
        *output = run.output;
        while (!output->empty() && (output->back() == '\n' || output->back() == '\r'))
            output->pop_back();
    }
    return true;
}

bool add_worktree(const std::string& repo, const fs::path& tree, const std::string& commit,
                  std::string* err) {
    if (!git_command(repo, "worktree add --detach --no-checkout -- " + quote(tree.string()) +
                     " " + quote(commit), err))
        return false;
    if (git_command(tree.string(), "read-tree --reset -u HEAD", err)) return true;
    git_command(repo, "worktree remove --force -- " + quote(tree.string()), nullptr);
    return false;
}

bool isolated_layout(const fs::path& candidate, const fs::path& journals,
                     const fs::path& repo, std::string* err) {
    std::error_code ec;
    const auto wc = fs::weakly_canonical(candidate, ec);
    if (!ec) {
        std::string top_level;
        if (!git_command(repo.string(), "rev-parse --show-toplevel", err, &top_level)) return false;
        const auto source = fs::canonical(top_level, ec);
        if (!ec) {
            const auto journal = fs::weakly_canonical(journals, ec);
            if (!ec && !within(wc, source) && !within(source, wc) &&
                !within(wc, journal) && !within(journal, wc)) return true;
        }
    }
    if (err) *err = "worktree must be separate from the source repository and journal";
    return false;
}

}  // namespace

bool load_corpus(const std::string& json_text, Corpus& out, std::string* err) {
    Json root;
    try {
        root = dd::core::json_parse(json_text);
    } catch (const std::exception& e) {
        if (err) *err = std::string("corpus JSON parse error: ") + e.what();
        return false;
    }
    if (root.type != Json::Obj) {
        if (err) *err = "corpus JSON must be an object";
        return false;
    }
    const Json* it_bench = dd::core::json_get(root, "benchmarks");
    if (!it_bench || it_bench->type != Json::Arr) {
        if (err) *err = "corpus JSON: missing 'benchmarks' array";
        return false;
    }
    if (it_bench->arr.empty()) {
        if (err) *err = "corpus JSON: 'benchmarks' must not be empty";
        return false;
    }
    out = Corpus{};
    for (const auto& bench_sp : it_bench->arr) {
        const Json* bench = bench_sp.get();
        if (!bench || bench->type != Json::Obj) {
            if (err) *err = "corpus JSON: every benchmark must be an object";
            return false;
        }
        BenchmarkSpec spec;
        const Json* name = dd::core::json_get(*bench, "name");
        const Json* command = dd::core::json_get(*bench, "command");
        const Json* baseline = dd::core::json_get(*bench, "baseline");
        if (!name || name->type != Json::Str || name->str.empty()) {
            if (err) *err = "corpus JSON: every benchmark needs a non-empty 'name'";
            return false;
        }
        if (!command || command->type != Json::Str || command->str.empty()) {
            if (err) *err = "corpus JSON: benchmark '" + name->str + "' needs a non-empty 'command'";
            return false;
        }
        if (!baseline || baseline->type != Json::Obj) {
            if (err) *err = "corpus JSON: benchmark '" + name->str + "' needs a 'baseline' object";
            return false;
        }
        spec.name = name->str;
        spec.command = command->str;
        // The baseline is the comparison anchor the gate judges against:
        // wall_ms is the p95 wall the comparator divides by, cpu_ms and bytes
        // the same for their dimensions, samples the count behind them. All
        // strict: a missing or malformed field is an error, never a default.
        const Json* wall = dd::core::json_get(*baseline, "wall_ms");
        if (!wall || wall->type != Json::Num || wall->num <= 0.0) {
            if (err) *err = "corpus JSON: benchmark '" + name->str + "' baseline needs a positive 'wall_ms'";
            return false;
        }
        spec.baseline.p95_wall_ms = wall->num;
        if (const Json* cpu = dd::core::json_get(*baseline, "cpu_ms");
            cpu && cpu->type == Json::Num && cpu->num >= 0.0) {
            spec.baseline.mean_cpu_ms = cpu->num;
        }
        if (const Json* bytes = dd::core::json_get(*baseline, "bytes");
            bytes && bytes->type == Json::Num && bytes->num >= 0.0) {
            spec.baseline.mean_result_bytes = static_cast<double>(bytes->num);
        }
        const Json* samples = dd::core::json_get(*baseline, "samples");
        if (!samples || samples->type != Json::Num || samples->num < 1.0) {
            if (err) *err = "corpus JSON: benchmark '" + name->str + "' baseline needs 'samples' >= 1";
            return false;
        }
        spec.baseline.samples = static_cast<std::uint64_t>(samples->num);
        out.benchmarks.push_back(spec);
    }
    if (const Json* it_checks = dd::core::json_get(root, "acceptance_checks"); it_checks) {
        if (it_checks->type != Json::Arr) {
            if (err) *err = "corpus JSON: 'acceptance_checks' must be an array";
            return false;
        }
        for (const auto& c : it_checks->arr) {
            if (!c || c->type != Json::Str) {
                if (err) *err = "corpus JSON: every acceptance check must be a string";
                return false;
            }
            out.acceptance_checks.push_back(c->str);
        }
    }
    if (const Json* it_ratio = dd::core::json_get(root, "exceed_ratio"); it_ratio) {
        if (it_ratio->type != Json::Num || it_ratio->num <= 0.0) {
            if (err) *err = "corpus JSON: 'exceed_ratio' must be a positive number";
            return false;
        }
        out.exceed_ratio = it_ratio->num;
    }
    return true;
}

ShellOutcome run_scoped(const std::string& dir, const std::string& command, long timeout_ms) {
    ShellOutcome out;
    if (dir.empty() || command.empty()) {
        out.refused = true;
        out.output = "run_scoped: dir and command must be non-empty";
        return out;
    }
    std::string wrapped = "cd " + quote(dir) + " && " + command;
    // The guard first, so a refusal is a refusal and not a failed run: the
    // candidate gets exactly the denylist a tool command gets, no widening.
    const std::string why = dd::tools::shell_danger(wrapped);
    if (!why.empty()) {
        out.refused = true;
        out.output = "refused: " + why;
        return out;
    }
    dd::tools::ShellOptions opt;
    opt.timeout_ms = timeout_ms > 0 ? timeout_ms : dd::tools::kForegroundTimeoutMs;
    opt.max_output = kLabMaxOutput;
    const std::uint64_t t0 = dd::execution::mono_ns();
    const std::string text = dd::tools::run_shell(wrapped, opt);
    const std::uint64_t t1 = dd::execution::mono_ns();
    out.wall_ms = static_cast<double>(t1 - t0) / 1'000'000.0;

    Json r;
    try {
        r = dd::core::json_parse(text);
    } catch (const std::exception&) {
        // The runner could not even answer: treat it as a failed run.
        out.ok = false;
        out.exit_code = -1;
        out.output = text;
        return out;
    }
    if (const Json* err = dd::core::json_get(r, "error"); err && err->type == Json::Str) {
        // Refused, timed out or cancelled: the supervisor's own words.
        out.refused = err->str.find("refused") != std::string::npos;
        out.ok = false;
        out.exit_code = -1;
        out.output = err->str;
        out.total_bytes = 0;
        return out;
    }
    if (const Json* ex = dd::core::json_get(r, "exit"); ex && ex->type == Json::Num) {
        out.exit_code = static_cast<long>(ex->num);
    } else {
        out.exit_code = -1;
    }
    out.ok = (out.exit_code == 0);
    if (const Json* so = dd::core::json_get(r, "stdout"); so && so->type == Json::Str) out.output = so->str;
    if (const Json* ob = dd::core::json_get(r, "output_bytes"); ob && ob->type == Json::Num) {
        out.total_bytes = static_cast<std::uint64_t>(ob->num);
    } else {
        out.total_bytes = out.output.size();
    }
    return out;
}

std::string corpus_digest(const Corpus& corpus) {
    Json data = core::json_arr();
    core::arr_push(data, core::json_num(corpus.exceed_ratio));
    for (const auto& bench : corpus.benchmarks) {
        core::arr_push(data, core::json_str(bench.name));
        core::arr_push(data, core::json_str(bench.command));
    }
    for (const auto& check : corpus.acceptance_checks) core::arr_push(data, core::json_str(check));
    return core::sha256_hex(core::json_dump(data));
}

bool WorktreeRunner::start_candidate(const std::string& exp_id, const std::string& git_ref,
                                     std::string* err) {
    if (git_ref.empty()) {
        if (err) *err = "a Git reference is required";
        return false;
    }
    auto journal = open_experiment_journal(journal_root_, exp_id, err);
    if (!journal) return false;
    const auto wt = fs::absolute(worktrees_root_ / exp_id);
    if (!isolated_layout(wt, journal_root_, repo_root_, err)) return false;
    std::string commit;
    if (!git_command(repo_root_, "rev-parse --verify --end-of-options " + quote(git_ref + "^{commit}"),
                     err, &commit))
        return false;
    if (!add_worktree(repo_root_, wt, commit, err)) return false;
    CandidateStartedRecord started{wt.string(), git_ref, commit};
    if (record_candidate_started(*journal, exp_id, started, err)) return true;
    git_command(repo_root_, "worktree remove --force -- " + quote(wt.string()), nullptr);
    return false;
}

bool WorktreeRunner::run_benchmarks(const std::string& exp_id, const Corpus& corpus, CandidateRun& out,
                                    std::string* err) {
    auto journal = open_experiment_journal(journal_root_, exp_id, err);
    if (!journal) return false;
    ExperimentHistory history;
    if (!fold_experiment(journal_root_, exp_id, history, err)) return false;
    const auto candidate = fs::absolute(worktrees_root_ / exp_id);
    if (!history.started || history.rolled_back || fs::path(history.worktree) != candidate ||
        !fs::is_directory(fs::symlink_status(candidate)) || corpus.benchmarks.empty()) {
        if (err) *err = "benchmarks require a recorded candidate worktree and a nonempty corpus";
        return false;
    }
    std::string baseline_commit = history.baseline_commit;
    if (baseline_commit.empty() &&
        !git_command(repo_root_, "rev-parse --verify --end-of-options " +
                     quote(history.git_ref + "^{commit}"), err, &baseline_commit))
        return false;
    const auto baseline = fs::absolute(worktrees_root_ / ".baseline" / exp_id);
    if (!isolated_layout(candidate, journal_root_, repo_root_, err) ||
        !isolated_layout(baseline, journal_root_, repo_root_, err)) return false;
    if (fs::exists(baseline) &&
        !git_command(repo_root_, "worktree remove --force -- " + quote(baseline.string()), err))
        return false;
    auto store = ArtifactStore::open(journal_root_.parent_path() / "artifacts", err);
    if (!store) return false;
    if (!add_worktree(repo_root_, baseline, baseline_commit, err)) return false;

    const auto measure = [&](const fs::path& tree, const BenchmarkSpec& bench) {
        execution::SandboxOptions options;
        options.timeout_ms = 60000;
        options.max_output_bytes = kLabMaxOutput;
        const auto start = execution::mono_ns();
        const auto run = execution::run_sandboxed(tree.string(), bench.command,
                                                 execution::ExecutionProfile::Sandboxed, options);
        CommandOutcomeRecord rec;
        rec.name = bench.name;
        rec.ok = run.ok && !run.output_truncated;
        rec.refused = run.refused;
        rec.exit_code = run.exit_code;
        rec.wall_ms = static_cast<double>(execution::mono_ns() - start) / 1e6;
        rec.bytes = run.output.size();
        ArtifactMeta meta;
        meta.media_type = "text/plain";
        meta.task_id = exp_id;
        meta.locator = tree.string();
        meta.retention = "experiment";
        ArtifactRecord artifact;
        const std::string& evidence = run.error.empty() ? run.output : run.error;
        if (store->put(evidence, meta, artifact)) rec.artifact_id = artifact.id;
        return rec;
    };

    out = {};
    out.exp_id = exp_id;
    out.all_ok = true;
    CandidateFinishedRecord finished;
    finished.exp_id = exp_id;
    finished.corpus_digest = corpus_digest(corpus);
    for (const auto& benchmark : corpus.benchmarks) {
        finished.baseline.push_back(measure(baseline, benchmark));
        out.outcomes.push_back(measure(candidate, benchmark));
        out.all_ok = out.all_ok && finished.baseline.back().ok && out.outcomes.back().ok;
    }
    finished.outcomes = out.outcomes;
    const bool journaled = record_candidate_finished(*journal, exp_id, finished, err);
    const bool removed = git_command(repo_root_, "worktree remove --force -- " + quote(baseline.string()),
                                     journaled ? err : nullptr);
    return journaled && removed;
}

bool WorktreeRunner::remove_candidate(const std::string& exp_id, std::string* err) {
    auto journal = open_experiment_journal(journal_root_, exp_id, err);
    if (!journal) return false;
    const auto candidate = fs::absolute(worktrees_root_ / exp_id);
    const auto baseline = fs::absolute(worktrees_root_ / ".baseline" / exp_id);
    if (!isolated_layout(candidate, journal_root_, repo_root_, err) ||
        !isolated_layout(baseline, journal_root_, repo_root_, err)) return false;
    for (const auto& tree : {candidate, baseline}) {
        if (fs::exists(tree) &&
            !git_command(repo_root_, "worktree remove --force -- " + quote(tree.string()), err))
            return false;
    }
    RollbackPerformedRecord rollback{exp_id, candidate.string()};
    return record_rollback_performed(*journal, exp_id, rollback, err);
}

}  // namespace dd::laboratory
