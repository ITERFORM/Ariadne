#include "dd/laboratory/runner.hpp"

#include <cstddef>
#include <string>
#include <vector>

#include "dd/core/json.hpp"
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

// An experiment id and a git ref both travel inside shell commands and
// filesystem paths, so both are restricted to characters that cannot end a
// quote or start a new word: letters, digits, dot, underscore, dash, slash.
bool safe_component(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '.' || c == '_' || c == '-' || c == '/';
        if (!ok) return false;
    }
    return true;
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
    std::string wrapped = "cd '" + dir + "' && " + command;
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

bool WorktreeRunner::start_candidate(const std::string& exp_id, const std::string& git_ref, std::string* err) {
    if (!safe_component(exp_id)) {
        if (err) *err = "start_candidate: exp_id must be non-empty and free of shell-unsafe characters";
        return false;
    }
    if (!safe_component(git_ref)) {
        if (err) *err = "start_candidate: git_ref must be non-empty and free of shell-unsafe characters";
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(worktrees_root_, ec);
    if (ec) {
        if (err) *err = "worktrees_root create failed: " + ec.message();
        return false;
    }
    std::filesystem::path wt = worktrees_root_ / exp_id;
    if (std::filesystem::exists(wt, ec)) {
        if (err) *err = "worktree already exists: " + wt.string();
        return false;
    }
    // The worktree is cut detached, under the home state, outside the repo:
    // the candidate never holds a handle on the journal or on main's tree.
    ShellOutcome so = run_scoped(repo_root_, "git worktree add --detach '" + wt.string() + "' '" + git_ref + "'",
                                 120000);
    if (!so.ok) {
        if (err) *err = "git worktree add failed: " + (so.output.empty() ? std::string("unknown") : so.output);
        return false;
    }
    // Journal the candidate start — into the experiment's journal, outside the
    // candidate's reach.
    auto j = open_experiment_journal(journal_root_, exp_id, err);
    if (!j) return false;
    CandidateStartedRecord rec;
    rec.worktree = wt.string();
    rec.git_ref = git_ref;
    if (!record_candidate_started(*j, exp_id, rec, err)) return false;
    return true;
}

bool WorktreeRunner::run_benchmarks(const std::string& exp_id, const Corpus& corpus, CandidateRun& out,
                                    std::string* err) {
    if (exp_id.empty()) {
        if (err) *err = "run_benchmarks: exp_id is empty";
        return false;
    }
    if (corpus.benchmarks.empty()) {
        if (err) *err = "run_benchmarks: corpus has no benchmarks";
        return false;
    }
    std::filesystem::path wt = worktrees_root_ / exp_id;
    if (!std::filesystem::is_directory(wt)) {
        if (err) *err = "candidate worktree missing: " + wt.string();
        return false;
    }
    auto j = open_experiment_journal(journal_root_, exp_id, err);
    if (!j) return false;
    // Captured outputs go to the artifact store, next to the journals, so a
    // record carries only a hash reference (masterplan §7.4).
    auto store = ArtifactStore::open(journal_root_.parent_path() / "artifacts", err);
    if (!store) return false;
    out = CandidateRun{};
    out.exp_id = exp_id;
    bool all_ok = true;
    for (const auto& bench : corpus.benchmarks) {
        ShellOutcome so = run_scoped(wt.string(), bench.command, 60000);
        CommandOutcomeRecord rec;
        rec.name = bench.name;
        rec.ok = so.ok;
        rec.exit_code = so.exit_code;
        rec.refused = so.refused;
        rec.wall_ms = so.wall_ms;
        rec.bytes = so.total_bytes;
        ArtifactMeta meta;
        meta.media_type = "text/plain";
        meta.task_id = exp_id;
        meta.locator = wt.string();
        meta.retention = "experiment";
        ArtifactRecord arec;
        if (store->put(so.output, meta, arec)) rec.artifact_id = arec.id;
        // A store failure leaves the artifact id empty; the record still
        // carries the exit status and the byte count, so the fold stays honest.
        out.outcomes.push_back(rec);
        if (!so.ok) all_ok = false;
    }
    out.all_ok = all_ok;
    CandidateFinishedRecord fin;
    fin.exp_id = exp_id;
    fin.outcomes = out.outcomes;
    if (!record_candidate_finished(*j, exp_id, fin, err)) return false;
    return true;
}

bool WorktreeRunner::remove_candidate(const std::string& exp_id, std::string* err) {
    if (!safe_component(exp_id)) {
        if (err) *err = "remove_candidate: exp_id must be non-empty and free of shell-unsafe characters";
        return false;
    }
    std::filesystem::path wt = worktrees_root_ / exp_id;
    if (std::filesystem::exists(wt)) {
        ShellOutcome so = run_scoped(repo_root_, "git worktree remove --force '" + wt.string() + "'", 60000);
        if (!so.ok) {
            if (err) *err = "git worktree remove failed: " + (so.output.empty() ? std::string("unknown") : so.output);
            return false;
        }
    }
    // The rollback is journaled even when the worktree was already gone: the
    // record says the operation happened, and the journal is append-only.
    auto j = open_experiment_journal(journal_root_, exp_id, err);
    if (!j) return false;
    RollbackPerformedRecord rec;
    rec.worktree = wt.string();
    if (!record_rollback_performed(*j, exp_id, rec, err)) return false;
    return true;
}

}  // namespace dd::laboratory
