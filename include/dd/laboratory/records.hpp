#pragma once
// dd::laboratory::records — the journal record writers and the scorecard fold
// for the architectural evolution laboratory (masterplan W11).
//
// Every event the laboratory produces is a JournalEvent in the experiment's
// journal, in the same append-only format every other module writes: the
// scorecard is a pure fold over those bytes (records.cpp), and the journal
// lives in the home state, outside every candidate worktree — a candidate
// holds no journal handle, so it cannot append, rewrite or delete its own
// evidence. The fold reads the journal with the same replay the journal uses
// everywhere; nothing here trusts in-process state.

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "dd/execution/journal.hpp"

namespace dd::laboratory {

// ---- the records ----

struct ExperimentProposedRecord {
    std::string hypothesis;   // the falsifiable claim, one sentence
    std::string metric;       // what will be measured to decide it
    std::string source_task = {};
    std::uint64_t source_seq = 0;
};

struct CandidateStartedRecord {
    std::string worktree;     // the candidate's directory (home state, outside the repo)
    std::string git_ref;      // the commit-ish it was cut from
    std::string baseline_commit = {};
};

// One corpus command's outcome inside a candidate run.
struct CommandOutcomeRecord {
    std::string name;         // the corpus benchmark's name
    bool ok = false;          // exit code 0 and not refused
    long exit_code = 0;       // shell exit code (0 when refused: see ShellOutcome)
    bool refused = false;     // the supervisor's shell policy refused the command
    double wall_ms = 0.0;     // measured wall time of the run
    std::uint64_t bytes = 0;  // total result size the supervisor captured
    std::string artifact_id;  // content hash of the captured output ("" when not stored)
};

struct CandidateFinishedRecord {
    std::string exp_id;
    std::vector<CommandOutcomeRecord> outcomes;  // one per corpus command, in corpus order
    std::vector<CommandOutcomeRecord> baseline = {};
    std::string corpus_digest = {};
};

struct ScorecardComputedRecord {
    std::string exp_id;
    std::string verdict;      // "within" | "exceeded" | "no data" | "incomplete"
    std::vector<std::string> evidence;
};

struct PromotionDecidedRecord {
    std::string exp_id;
    bool promote;             // the approval gate's verdict
    bool operator_approved = false;
    std::vector<std::string> evidence;
    std::string why;          // empty when promoted; otherwise the reason
};

struct RollbackPerformedRecord {
    std::string exp_id;
    std::string worktree;     // removed
};

// The experiment's journal: journal_root/<exp_id>, created on demand. One
// writer at a time; the journal's own durability contract applies (fsync
// before ack, append-only, hash-chained).
std::unique_ptr<dd::execution::Journal> open_experiment_journal(
    const std::filesystem::path& journal_root, const std::string& exp_id, std::string* err);

// The writers. Each appends one record to the experiment's journal and
// returns false on failure (err receives the reason). The record's task_id
// is the experiment id; the record type is the event's EventType — the
// journal's own vocabulary, not a string inside the payload — so the fold
// discriminates on ev.type exactly like every other module's records.
bool record_experiment_proposed(dd::execution::Journal& j,
                                const std::string& exp_id,
                                const ExperimentProposedRecord& rec,
                                std::string* err);
bool record_candidate_started(dd::execution::Journal& j,
                              const std::string& exp_id,
                              const CandidateStartedRecord& rec,
                              std::string* err);
bool record_candidate_finished(dd::execution::Journal& j,
                               const std::string& exp_id,
                               const CandidateFinishedRecord& rec,
                               std::string* err);
bool record_scorecard_computed(dd::execution::Journal& j,
                               const std::string& exp_id,
                               const ScorecardComputedRecord& rec,
                               std::string* err);
bool record_promotion_decided(dd::execution::Journal& j,
                              const std::string& exp_id,
                              const PromotionDecidedRecord& rec,
                              std::string* err);
bool record_rollback_performed(dd::execution::Journal& j,
                               const std::string& exp_id,
                               const RollbackPerformedRecord& rec,
                               std::string* err);

// ---- the fold ----

// What the fold recovered for one experiment. Every field is read from the
// journal bytes; nothing is carried in process.
struct ExperimentHistory {
    std::string exp_id;
    int experiments_seen = 0;        // ExperimentProposed records for this id
    std::string hypothesis;          // from the ExperimentProposed record (latest)
    std::string metric;
    std::string source_task;
    std::string source_seq;
    bool started = false;            // a CandidateStarted record exists
    std::string worktree;
    std::string git_ref;
    std::string baseline_commit;
    std::string corpus_digest;
    std::vector<CommandOutcomeRecord> baseline;
    bool finished = false;           // a CandidateFinished record exists
    std::vector<CommandOutcomeRecord> outcomes;  // the latest CandidateFinished's outcomes
    bool scored = false;             // a ScorecardComputed record exists
    std::string scorecard_verdict;   // latest ScorecardComputed verdict
    std::vector<std::string> scorecard_evidence;
    bool promotion_decided = false;  // any PromotionDecided record exists
    bool promoted = false;           // the latest decision's promote flag
    std::string promotion_why;       // the latest decision's why
    bool rolled_back = false;        // a RollbackPerformed record exists
    int records = 0;                 // journal records examined for this exp
};

// Replays the experiment's journal directory and folds it into an
// ExperimentHistory. Returns false only when the journal cannot be read; a
// missing directory is not an error (an unknown experiment folds to the zero
// history with records == 0).
bool fold_experiment(const std::filesystem::path& journal_root,
                     const std::string& exp_id,
                     ExperimentHistory& out,
                     std::string* err);

// The next experiment id: "exp-<N+1>" where N is the highest number among
// the experiment journal directories (exp-<N>) under journal_root. Ids are
// never reused, so two experiments can never share a journal directory.
std::string next_experiment_id(const std::filesystem::path& journal_root);

}  // namespace dd::laboratory
