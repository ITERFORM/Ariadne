#pragma once
// dd/know/event.hpp — what the router tells whoever learns from it.
//
// The router emits; it never waits and never learns. An EventSink is one push onto a queue
// (NullSink by default, so learning off is the router of P4, byte for byte). An Overlay is the read
// side: priors and learned terms a catalogue folds in while it builds its next snapshot.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "dd/know/policy.hpp"
#include "dd/know/signal.hpp"
#include "dd/know/types.hpp"

namespace dd {
namespace know {

struct Event {
    enum class Type : uint8_t {
        Offered,          // a pointer line was delivered for `uri`
        OpenedByRouter,   // the head was opened for the model (auto_open)
        OpenedByModel,    // the model read `uri` itself
        Calls,            // a batch of tool calls finished (`call` holds one; one Event per call)
        TurnStart,        // a user turn began (`key` = distilled query digest)
        TurnEnd,
        Rebase,
        Tripwire,         // a rule held a call (`uri` = rule://name)
        Stall,            // the stall trigger fired (`reason` = identical|blind)
        Shadow,           // a hit with matched >= 2 that missed the offer bar: the counterfactual
        // W17 (Phase 4): verified task outcomes from the execution fabric.
        // These carry a verification reference (journal seq + graph digest) and
        // are the only task outcomes that may enter the learn pipeline.
        TaskVerifiedSuccess,  // task reached Succeeded with all criteria passed
        TaskVerifiedFailure,  // task reached a non-success terminal state
    };
    Type type = Type::Offered;
    uint64_t ts_ns = 0;                 // wall clock; ordering is by the sink's sequence, not this
    uint32_t turn = 0, round = 0, epoch = 0;
    Uri uri;
    Placement where = Placement::QuestionNote;
    std::string reason;                 // the trigger: turn | shift | failure | stall | ask
    std::string key;                    // error signature / intent / query digest
    std::vector<std::string> terms;     // distilled query terms (<= 12) that produced the hit
    float score = 0, mass = 0;
    int matched = 0;
    CallRecord call;                    // Type::Calls
    // W17 (Phase 4): task-verified outcome fields. Populated only for
    // TaskVerifiedSuccess / TaskVerifiedFailure events.
    struct TaskOutcome {
        std::string task_id;            // the runtime task id
        std::string journal_seq;        // the TaskTerminal event's seq
        std::string graph_digest;       // the graph digest from the same event
        std::vector<std::string> criteria;  // the acceptance criteria that were evaluated
        bool all_passed = false;        // whether every criterion passed
        std::string journal_dir;
        std::string final_state;        // the terminal state name (Succeeded, Partial, Failed, ...)
    };
    std::optional<TaskOutcome> task;    // Type::TaskVerifiedSuccess / TaskVerifiedFailure
};

class EventSink {
public:
    virtual ~EventSink() = default;
    virtual void emit(Event&& e) noexcept = 0;   // wait-free for the caller; drops (and counts) rather than blocks
};

class NullSink final : public EventSink {
public:
    void emit(Event&&) noexcept override {}
};

// What a card was offered for, and what the model actually opened. Decayed, folded by the curator: a card
// offered often and opened almost never is a card the offer bar surfaced and the demand channel refused.
struct Demand {
    double offered = 0, opened = 0;   // decayed counts at the fold's now
    double lcb = 0.5;                 // Wilson lower bound of opened/offered; 0.5 when there is no evidence
};

class Overlay {
public:
    virtual ~Overlay() = default;
    virtual double prior(const Uri&) const { return 1.0; }                 // multiplies Card::prior; in [0.5, 1.5]
    virtual void learned_terms(const Uri&, std::vector<Term>&) const {}    // the Bm25f `learned` field
    virtual uint64_t version() const { return 0; }                         // a catalogue rebuilds when this moves
    // Demand is not card content: it never moves version(), so the router can ask it every turn without
    // rebuilding a catalogue. Nothing else decides whether a card may be offered.
    virtual Demand demand(const Uri&) const { return {}; }
};

}  // namespace know
}  // namespace dd
