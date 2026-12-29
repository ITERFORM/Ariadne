#pragma once
// dd/know/engineering.hpp — the engineering preflight: what the work IS, as bounded facts.
//
// A question about a repository is not only a sentence. It is a workspace, a subsystem, the files
// in play, the symbols named in them, and the ledger the turn is a step of. Retrieval that hears
// only the sentence cannot find the contract the turn needs — that is the GGUF regression: the
// enum was stored, the question never carried the words that would have retrieved it.
//
// EngineeringQuery is that restatement, built from facts the session actually has. Never invented,
// never unbounded: every list is capped, every string is cut, and a facet with no source stays
// empty rather than guessed.
//
//   from_turn      the facts a turn start carries: the question, the workspace, the ledger
//   from_failure   those facts, plus the call that failed and its error signature
//   render         the words a retrieval is asked by, facet by facet, bounded
//
// The other half is the accounting. EvidenceUse counts what retrieval offered against what the
// session did with it, so "the model ignored the pointers" is a measurement, not a mood.

#include <cstddef>
#include <string>
#include <vector>

#include "dd/know/signal.hpp"

namespace dd {
namespace know {

struct EngineeringQuery {
    std::string workspace;              // the repository the work happens in ("" when unknown)
    std::string subsystem;              // the part of it in play: a directory, relative to the workspace
    std::vector<std::string> paths;     // files in play, bounded
    std::vector<std::string> symbols;   // identifiers named in the question or the failure, bounded
    std::vector<std::string> binaries;  // programs invoked
    std::string plan;                   // the open ledger items ("" when none)
    std::string tool;                   // the call that failed ("" when no failure)
    std::string error;                  // its error signature ("" when no failure)

    bool empty() const {
        return workspace.empty() && subsystem.empty() && paths.empty() && symbols.empty() &&
               binaries.empty() && plan.empty() && tool.empty() && error.empty();
    }
    bool has_failure() const { return !error.empty(); }
};

// Is this a task about a repository, a compiler, a binary format, a protocol or a runtime — the
// work where a contract exists and reconstructing one from memory is the regression?
bool engineering_task(const std::string& text);

// Is this failure about a contract rather than about the environment (a missing file, a refused
// permission, a dead socket)? Those are the failures a stored contract would have prevented, and
// the ones worth the pod's time on their FIRST sighting.
bool engineering_failure(const CallRecord& call);

EngineeringQuery from_turn(const TurnStarted& t);
EngineeringQuery from_failure(const CallRecord& call, const EngineeringQuery& base);

// The words a retrieval is asked by. Bounded to `max_chars`; empty facets contribute nothing.
std::string render(const EngineeringQuery& q, size_t max_chars = 600);

// ---- evidence accounting ----
//
// offered/opened are the router's own acts. relevant is the router's judgement that the pointer
// matched the work. used is observed: a later call referenced it. stale and conflicting are
// observed too — a card whose revision moved under the session, and two confident cards about one
// group offered together, which the model must resolve rather than have silently picked between.
struct EvidenceUse {
    int offered = 0, opened = 0, relevant = 0, stale = 0, conflicting = 0, used = 0;
    bool empty() const { return offered + opened + relevant + stale + conflicting + used == 0; }
    std::string summary() const;   // "3 offered, 1 opened, 1 used" — only the non-zero dimensions
};

}  // namespace know
}  // namespace dd