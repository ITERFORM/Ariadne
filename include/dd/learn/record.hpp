#pragma once
// dd/learn/record.hpp — what the journal holds. The journal is the truth: every aggregate is a fold over these.

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "dd/know/event.hpp"

namespace dd {
namespace learn {

enum class Outcome : uint8_t { Ignored, Opened, Helped, Failed, Vetoed };
const char* outcome_name(Outcome o);

// W17 (Phase 4): a verification reference ties a learned record to the durable
// execution journal that proved the outcome. A record without one is rejected
// at ingestion (constraint 6: unverified model claims never enter). The
// reference is the journal seq + graph digest of the TaskTerminal event that
// carries the verdict.
struct VerificationRef {
    std::string journal_seq;    // the TaskTerminal event's seq (or a digest of it)
    std::string graph_digest;   // the graph digest from the same event
    std::string task_id;
    bool valid() const {
        return !journal_seq.empty() && !graph_digest.empty() && !task_id.empty();
    }
};

enum class State : uint8_t { Draft, Probation, Active, Dormant, Retired, Rejected };
const char* state_name(State s);

// One raw router event, as emitted (the Observer re-reads these to build exposures).
struct EventRec { know::Event e; };

// What an exposure turned out to be worth: written by the CreditAssigner, folded into CardStats.
struct OutcomeRec {
    know::Uri uri;
    Outcome outcome = Outcome::Ignored;
    std::string trigger;                 // turn | shift | failure | stall
    float weight = 1.0f;                 // 1 for the top offer, 0.5 below (position bias)
    std::vector<std::string> terms;      // the query terms of the exposure (Affinity candidates)
    uint32_t episode = 0;                // distinct-episode counter for the affinity promotion rule
    int64_t ts = 0;                      // unix seconds
    // W17 (Phase 4): the verification reference for task-verified outcomes.
    // Empty for legacy outcomes (router exposures); required for task outcomes.
    std::optional<VerificationRef> verification;
};

// A lifecycle step for a learned skill.
struct StateRec { know::Uri uri; State from = State::Draft, to = State::Draft; std::string why; int64_t ts = 0; };

// A drafted or rejected skill (the content lives on disk; the journal keeps the digest and the verdict).
struct DraftRec { std::string slug, category, digest, verdict; bool accepted = false; int64_t ts = 0; };

// `forget`: the fold drops everything about this uri and ignores earlier records for it.
struct TombstoneRec { know::Uri uri; int64_t ts = 0; };

// One tool call, boiled down to the shape the call-rhythm fold uses: which tool ran what kind of
// command, how long it took, how big the result was, and whether it failed. No arguments, no paths,
// no error text — the journal keeps the rhythm, not the work.
struct CallRec {
    std::string tool;             // run_terminal, read_file, mazemaker_recall, ...
    std::string cls;              // the bash command class (binaries[0]) when the tool ran a command, else ""
    uint32_t bytes = 0;           // the result's size: the token proxy
    int64_t duration_ms = 0;      // wall time; 0 when it was not measured
    bool failed = false;
    int64_t ts = 0;               // unix seconds
};

using Record = std::variant<EventRec, OutcomeRec, StateRec, DraftRec, TombstoneRec, CallRec>;

}  // namespace learn
}  // namespace dd
