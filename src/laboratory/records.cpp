#include "dd/laboratory/records.hpp"

#include <sys/stat.h>
#include <sys/types.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "dd/core/json.hpp"

using dd::core::Json;
using dd::execution::EventType;
using dd::execution::Journal;
using dd::execution::JournalEvent;

namespace dd::laboratory {

namespace {

std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

// Appends one record. The event type carries the record identity (the
// journal's own vocabulary); the payload is the record's fields and nothing
// else. append() returns 0 when the record was rejected or the write failed;
// valid() is checked first so err names the reason.
bool append_record(Journal& j, EventType type, const std::string& exp_id,
                   const Json& payload, std::string* err) {
    JournalEvent ev;
    ev.type = type;
    ev.task_id = exp_id;
    ev.timestamp_ns = now_ns();
    ev.payload = payload;
    std::string why;
    if (!ev.valid(&why)) {
        if (err) *err = "record rejected: " + why;
        return false;
    }
    const auto write = j.append_with(ev, execution::Durability::Sync);
    if (!write.appended || !write.durable) {
        if (err) *err = "journal append failed (write or sync error; see counters)";
        return false;
    }
    return true;
}

void ensure_dir(const std::filesystem::path& p) {
    std::error_code ec;
    std::filesystem::create_directories(p, ec);  // idempotent
}

std::string mkdir_err_prefix(const std::filesystem::path& p) {
    struct stat st {};
    if (stat(p.c_str(), &st) != 0)
        return p.string() + " (cannot stat: " + std::string(std::strerror(errno)) + ")";
    return p.string();
}

bool check_dir(const std::filesystem::path& p, std::string* err) {
    struct stat st {};
    if (stat(p.c_str(), &st) != 0) return true;  // does not exist: fine, will be created
    if (!S_ISDIR(st.st_mode)) {
        if (err) *err = mkdir_err_prefix(p) + " is not a directory";
        return false;
    }
    return true;
}

Json outcomes_to_json(const std::vector<CommandOutcomeRecord>& outcomes) {
    Json arr = dd::core::json_arr();
    for (const auto& o : outcomes) {
        Json item = dd::core::json_obj();
        dd::core::obj_set(item, "name", dd::core::json_str(o.name));
        dd::core::obj_set(item, "ok", dd::core::json_bool(o.ok));
        dd::core::obj_set(item, "exit_code", dd::core::json_num(static_cast<double>(o.exit_code)));
        dd::core::obj_set(item, "refused", dd::core::json_bool(o.refused));
        dd::core::obj_set(item, "wall_ms", dd::core::json_num(o.wall_ms));
        dd::core::obj_set(item, "bytes", dd::core::json_num(static_cast<double>(o.bytes)));
        dd::core::obj_set(item, "artifact_id", dd::core::json_str(o.artifact_id));
        dd::core::arr_push(arr, item);
    }
    return arr;
}

CommandOutcomeRecord outcome_from_json(const Json& j) {
    CommandOutcomeRecord o;
    if (const Json* v = dd::core::json_get(j, "name"); v && v->type == Json::Str) o.name = v->str;
    if (const Json* v = dd::core::json_get(j, "ok"); v && v->type == Json::Bool) o.ok = v->b;
    if (const Json* v = dd::core::json_get(j, "exit_code"); v && v->type == Json::Num)
        o.exit_code = static_cast<long>(v->num);
    if (const Json* v = dd::core::json_get(j, "refused"); v && v->type == Json::Bool) o.refused = v->b;
    if (const Json* v = dd::core::json_get(j, "wall_ms"); v && v->type == Json::Num) o.wall_ms = v->num;
    if (const Json* v = dd::core::json_get(j, "bytes"); v && v->type == Json::Num)
        o.bytes = static_cast<std::uint64_t>(v->num);
    if (const Json* v = dd::core::json_get(j, "artifact_id"); v && v->type == Json::Str) o.artifact_id = v->str;
    return o;
}

std::vector<CommandOutcomeRecord> outcomes_from_json(const Json& arr) {
    std::vector<CommandOutcomeRecord> out;
    if (arr.type != Json::Arr) return out;
    for (const auto& item : arr.arr) {
        if (item && item->type == Json::Obj) out.push_back(outcome_from_json(*item));
    }
    return out;
}

std::vector<std::string> strings_from_json(const Json& arr) {
    std::vector<std::string> out;
    if (arr.type != Json::Arr) return out;
    for (const auto& item : arr.arr) {
        if (item && item->type == Json::Str) out.push_back(item->str);
    }
    return out;
}

}  // namespace

std::unique_ptr<Journal> open_experiment_journal(const std::filesystem::path& journal_root,
                                                 const std::string& exp_id,
                                                 std::string* err) {
    if (journal_root.empty()) {
        if (err) *err = "journal_root is empty";
        return nullptr;
    }
    if (exp_id.empty() || exp_id.front() == '.' ||
        exp_id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") != std::string::npos) {
        if (err) *err = "invalid experiment id";
        return nullptr;
    }
    std::filesystem::path dir = journal_root / exp_id;
    if (!check_dir(dir, err)) return nullptr;
    ensure_dir(dir);
    dd::execution::JournalOptions opts;  // the journal's own durability defaults
    auto j = Journal::open(dir, opts, err);
    if (!j) return nullptr;
    return j;
}

bool record_experiment_proposed(Journal& j, const std::string& exp_id,
                                const ExperimentProposedRecord& rec, std::string* err) {
    Json p = dd::core::json_obj();
    dd::core::obj_set(p, "hypothesis", dd::core::json_str(rec.hypothesis));
    dd::core::obj_set(p, "metric", dd::core::json_str(rec.metric));
    if (rec.source_seq) {
        dd::core::obj_set(p, "source_task", dd::core::json_str(rec.source_task));
        dd::core::obj_set(p, "source_seq", dd::core::json_str(std::to_string(rec.source_seq)));
    }
    return append_record(j, EventType::ExperimentProposed, exp_id, p, err);
}

bool record_candidate_started(Journal& j, const std::string& exp_id,
                              const CandidateStartedRecord& rec, std::string* err) {
    Json p = dd::core::json_obj();
    dd::core::obj_set(p, "worktree", dd::core::json_str(rec.worktree));
    dd::core::obj_set(p, "git_ref", dd::core::json_str(rec.git_ref));
    dd::core::obj_set(p, "baseline_commit", dd::core::json_str(rec.baseline_commit));
    return append_record(j, EventType::CandidateStarted, exp_id, p, err);
}

bool record_candidate_finished(Journal& j, const std::string& exp_id,
                               const CandidateFinishedRecord& rec, std::string* err) {
    Json p = dd::core::json_obj();
    dd::core::obj_set(p, "exp_id", dd::core::json_str(rec.exp_id));
    dd::core::obj_set(p, "outcomes", outcomes_to_json(rec.outcomes));
    dd::core::obj_set(p, "baseline", outcomes_to_json(rec.baseline));
    dd::core::obj_set(p, "corpus_digest", dd::core::json_str(rec.corpus_digest));
    return append_record(j, EventType::CandidateFinished, exp_id, p, err);
}

bool record_scorecard_computed(Journal& j, const std::string& exp_id,
                               const ScorecardComputedRecord& rec, std::string* err) {
    Json ev = dd::core::json_arr();
    for (const auto& e : rec.evidence) dd::core::arr_push(ev, dd::core::json_str(e));
    Json p = dd::core::json_obj();
    dd::core::obj_set(p, "exp_id", dd::core::json_str(rec.exp_id));
    dd::core::obj_set(p, "verdict", dd::core::json_str(rec.verdict));
    dd::core::obj_set(p, "evidence", ev);
    return append_record(j, EventType::ScorecardComputed, exp_id, p, err);
}

bool record_promotion_decided(Journal& j, const std::string& exp_id,
                              const PromotionDecidedRecord& rec, std::string* err) {
    Json ev = dd::core::json_arr();
    for (const auto& e : rec.evidence) dd::core::arr_push(ev, dd::core::json_str(e));
    Json p = dd::core::json_obj();
    dd::core::obj_set(p, "exp_id", dd::core::json_str(rec.exp_id));
    dd::core::obj_set(p, "promote", dd::core::json_bool(rec.promote));
    dd::core::obj_set(p, "operator_approved", dd::core::json_bool(rec.operator_approved));
    dd::core::obj_set(p, "evidence", ev);
    dd::core::obj_set(p, "why", dd::core::json_str(rec.why));
    return append_record(j, EventType::PromotionDecided, exp_id, p, err);
}

bool record_rollback_performed(Journal& j, const std::string& exp_id,
                               const RollbackPerformedRecord& rec, std::string* err) {
    Json p = dd::core::json_obj();
    dd::core::obj_set(p, "exp_id", dd::core::json_str(rec.exp_id));
    dd::core::obj_set(p, "worktree", dd::core::json_str(rec.worktree));
    return append_record(j, EventType::RollbackPerformed, exp_id, p, err);
}

bool fold_experiment(const std::filesystem::path& journal_root,
                     const std::string& exp_id,
                     ExperimentHistory& out,
                     std::string* err) {
    out = ExperimentHistory{};
    out.exp_id = exp_id;
    std::filesystem::path dir = journal_root / exp_id;
    struct stat st {};
    if (stat(dir.c_str(), &st) != 0) {
        // No journal directory: nothing recorded. Not an error — an unknown
        // experiment folds to the zero history.
        return true;
    }
    if (!S_ISDIR(st.st_mode)) {
        if (err) *err = mkdir_err_prefix(dir) + " is not a directory";
        return false;
    }
    // The fold is a pure function of the journal bytes: replay hands over
    // every good record in order and nothing else. The same directory folded
    // twice yields the same history.
    std::vector<JournalEvent> events;
    events.reserve(64);
    Journal::replay(dir, [&](const JournalEvent& ev) { events.push_back(ev); });
    out.records = static_cast<int>(events.size());
    for (const auto& ev : events) {
        const Json& p = ev.payload;
        auto get_str = [&](const char* k) -> std::string {
            if (const Json* v = dd::core::json_get(p, k); v && v->type == Json::Str) return v->str;
            return {};
        };
        auto get_bool = [&](const char* k) -> bool {
            if (const Json* v = dd::core::json_get(p, k); v && v->type == Json::Bool) return v->b;
            return false;
        };
        switch (ev.type) {
            case EventType::ExperimentProposed:
                out.experiments_seen++;
                out.hypothesis = get_str("hypothesis");
                out.metric = get_str("metric");
                out.source_task = get_str("source_task");
                out.source_seq = get_str("source_seq");
                break;
            case EventType::CandidateStarted:
                out.started = true;
                out.worktree = get_str("worktree");
                out.git_ref = get_str("git_ref");
                out.baseline_commit = get_str("baseline_commit");
                out.finished = out.scored = out.promotion_decided = out.promoted = out.rolled_back = false;
                out.baseline.clear();
                out.outcomes.clear();
                out.corpus_digest.clear();
                break;
            case EventType::CandidateFinished:
                out.finished = true;
                out.scored = out.promotion_decided = out.promoted = false;
                out.corpus_digest = get_str("corpus_digest");
                if (const Json* baseline = dd::core::json_get(p, "baseline"))
                    out.baseline = outcomes_from_json(*baseline);
                else out.baseline.clear();
                if (const Json* v = dd::core::json_get(p, "outcomes"); v)
                    out.outcomes = outcomes_from_json(*v);
                break;
            case EventType::ScorecardComputed:
                out.scored = true;
                out.scorecard_verdict = get_str("verdict");
                if (const Json* v = dd::core::json_get(p, "evidence"); v)
                    out.scorecard_evidence = strings_from_json(*v);
                break;
            case EventType::PromotionDecided:
                out.promotion_decided = true;
                out.promoted = get_bool("promote");
                out.promotion_why = get_str("why");
                break;
            case EventType::RollbackPerformed:
                out.rolled_back = true;
                out.promoted = false;
                break;
            default:
                break;  // a journal may carry other records; the fold ignores them
        }
    }
    return true;
}

std::string next_experiment_id(const std::filesystem::path& journal_root) {
    int max_n = 0;
    std::error_code ec;
    if (!std::filesystem::is_directory(journal_root, ec)) return "exp-1";
    for (const auto& entry : std::filesystem::directory_iterator(journal_root, ec)) {
        if (!entry.is_directory()) continue;
        const std::string name = entry.path().filename().string();
        if (name.rfind("exp-", 0) != 0) continue;
        int n = 0;
        try {
            n = std::stoi(name.substr(4));
        } catch (const std::exception&) {
            continue;
        }
        if (n > max_n) max_n = n;
    }
    return "exp-" + std::to_string(max_n + 1);
}

}  // namespace dd::laboratory
