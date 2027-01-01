// W5 — the durable execution journal: the append-only, versioned record of
// every execution decision a task made, so a crash can be reconstructed to the
// last valid state instead of guessed at.
//
// Storage is the design dd::learn already proved (masterplan §7.1: prefer it
// rather than invent a database layer). A directory of segments seg-<n>.jnl,
// each a run of frames:
//
//   u32 len | u32 crc32c | u8 schema | u64 seq | payload
//
// len counts schema+seq+payload; the crc32c covers those same bytes, so a torn
// or flipped frame is detected at the byte level and cut, never read past. On
// top of that sits a SHA-256 chain: every record's digest is sha256 over its
// canonical bytes plus the previous record's digest, so reordering, dropping or
// substituting a record is detectable even when every frame's crc is fine.
//
// seq grows by one per record across segments and across restarts; it, not the
// clock, orders the journal. One writer thread owns a Journal; nothing here
// locks (masterplan §7.5). Large outputs never live in a record — they go to
// the artifact store (dd/execution/artifact.hpp) and are referenced by hash.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "dd/core/fslock.hpp"
#include "dd/core/json.hpp"
#include "dd/execution/graph.hpp"

namespace dd {
namespace execution {

// ---- event vocabulary (masterplan §7.1) ----
// The record types the journal must be able to carry. Status is never a
// free-form string: this enum plus the state machines in graph.hpp are the
// whole vocabulary.
enum class EventType : std::uint16_t {
    TaskCreated = 1,        // task specification accepted
    GraphValidated,         // graph validated
    GraphRejected,          // graph rejected
    NodeAuthorized,         // capability + budget check passed
    AuthorizationRefused,   // authorization refused
    OperationIntent,        // operation intent durable (before the side effect)
    ProcessStarted,         // process/job started
    OperationResult,        // operation result observed
    ArtifactProduced,       // artifact produced
    ArtifactHashRecorded,   // artifact hash recorded
    VerificationStarted,    // verification started
    CheckPassed,            // acceptance check passed
    CheckFailed,            // acceptance check failed
    NodeCommitted,          // node committed (terminal)
    NodeFailed,             // node failed (terminal)
    NodeCancelled,          // node cancelled (terminal)
    RecoveryDecision,       // recovery decision made after a crash
    CompensationIntent,     // compensation intent durable
    CompensationResult,     // compensation result observed
    TaskTerminal,           // task reached a terminal state
    // W17 (Phase 3): a revised graph was accepted under an existing
    // resume_task_id. Carries the revision number and the graph digest so a
    // reader can tell which round produced which node states.
    GraphRevisionAccepted,
    // W11 — the architectural evolution laboratory. These ride the same
    // journal format as every other record: the scorecard is a pure fold over
    // these bytes, and the journal lives in the home state, outside every
    // candidate worktree, so a candidate holds no journal handle and cannot
    // append, rewrite or delete its own evidence (masterplan W11).
    ExperimentProposed,     // hypothesis recorded: falsifiable statement + metric
    CandidateStarted,       // candidate worktree created from a git ref
    CandidateFinished,      // candidate corpus run completed; per-command results
    ScorecardComputed,      // the fold's verdict over the recorded outcomes
    PromotionDecided,       // approval-gate verdict, with the evidence it ran on
    RollbackPerformed,      // candidate worktree removed; promotion reverted
};

const char* event_type_name(EventType);
// False when the name is unknown; never throws.
bool event_type_from_name(std::string_view name, EventType& out);

// Schema version of a record. A reader that does not know a newer schema
// skips and counts the record (never rewrites it destructively); see §7.5.
constexpr std::uint8_t kJournalSchema = 1;

// A record is bounded metadata: event fields, an excerpt, artifact references.
// Large outputs belong in the artifact store, not here. This is the cap on the
// serialized record body (everything the frame header does not carry).
constexpr std::size_t kMaxRecordPayload = 64u << 10;

// ---- one journal record ----
// seq, prev_digest and digest are filled in by Journal::append (seq from the
// journal's counter, the digests by the chain). Everything else is set by the
// caller before appending. graph_revision is the ExecutionGraph.revision this
// event belongs to (W4: "system-assigned; the journal records it").
struct JournalEvent {
    std::uint64_t seq = 0;             // assigned by append; orders the journal
    std::string task_id;
    std::string node_id;               // empty for task-level events
    std::uint64_t timestamp_ns = 0;    // wall clock, ns since epoch
    EventType type = EventType::TaskCreated;
    std::string graph_revision;
    core::Json payload;                // bounded event body; stored verbatim
    std::string prev_digest;           // chain: digest of the previous record
    std::string digest;                // chain: sha256 over this record's canonical bytes

    // True when the record is structurally appendable: known type, a task id,
    // and a payload that serializes within the bound. Checked by append().
    bool valid(std::string* why) const;
};

// ---- canonical serialization and the chain ----
//
// canonical_event_json fixes a byte-stable serialization of a record: keys in
// a fixed order, seq and timestamp as decimal strings (a JSON double cannot
// hold ns-since-epoch exactly), the payload's object keys sorted recursively.
// Two records that mean the same thing serialize identically. With
// include_digest false the "digest" field is emitted empty — that is the exact
// byte string the SHA-256 chain is computed over.
std::string canonical_event_json(const JournalEvent& ev, bool include_digest);

// ---- durability classes and append outcomes (W13) ----
// Distinguishes "bytes written to the OS page cache" (appended) from
// "fdatasync completed" (durable). Consequential operations require Sync
// before the side effect starts; persistence failure fails closed.
enum class Durability : std::uint8_t {
    Buffered,  // write(2) succeeded; fdatasync follows JournalOptions policy
    Sync,      // write(2) + fdatasync(2) must both succeed before returning
};

struct AppendResult {
    std::uint64_t seq = 0;  // 0 when the record was not appended
    bool appended = false;  // frame bytes were written to the active segment
    bool durable = false;   // fdatasync succeeded covering this record
    std::string error;      // non-empty on validation, write, or sync failure
};

// W13: collision-resistant task id (prefix + 128 bits of CSPRNG hex + atomic
// monotonic sequence). Safe across PID reuse, restarts, and concurrent agents.
std::string make_task_id(std::string_view prefix = "fabric");

// ---- journal options and counters ----
struct JournalOptions {
    bool repair_torn_tail = true;
    std::size_t segment_bytes = 8u << 20;               // rotate before a record would pass this
    std::size_t sync_records = 256;                     // fdatasync after this many appends ...
    std::chrono::milliseconds sync_interval{2000};      // ... or when the oldest unsynced one is this old
    // W13: optional I/O fault-injection hooks for tests/probes (null in
    // production -> real write(2) and fdatasync(2)). Return 0 on success or a
    // positive errno code to simulate storage failure.
    std::function<int(int fd, const void* buf, std::size_t len)> write_fn;
    std::function<int(int fd)> sync_fn;
};

struct JournalCounters {
    std::uint64_t appended = 0, syncs = 0, rotations = 0, torn_bytes = 0,
                   write_errors = 0, sync_errors = 0, chain_breaks = 0, bad_segments = 0;
};

struct ReplayInfo {
    std::uint64_t records = 0;       // records handed to the callback
    std::uint64_t newer = 0;         // records from a newer schema: skipped, counted
    std::uint64_t undecodable = 0;   // crc fine, record not: skipped, counted
    std::uint64_t chain_broken = 0;  // crc fine, but the hash chain does not link: skipped
    std::uint64_t bad_segments = 0;  // segments that ended on a bad record before their end
    std::uint64_t torn_bytes = 0;    // bytes cut from a torn tail
    std::uint64_t last_seq = 0;      // highest seq seen in a good record
};

using EventFn = std::function<void(const JournalEvent&)>;

// ---- the journal ----
class Journal {
public:
    // Opens (creating if needed) the journal in dir, recovering any torn tail
    // and re-establishing the chain from the last good record. err receives
    // the reason on failure. One writer thread at a time.
    static std::unique_ptr<Journal> open(const std::filesystem::path& dir, JournalOptions opt,
                                         std::string* err = nullptr);
    ~Journal();
    Journal(const Journal&) = delete;
    Journal& operator=(const Journal&) = delete;

    // Appends one record with the requested durability class. Fills ev.seq,
    // ev.prev_digest and ev.digest, frames it with length + crc32c, writes it,
    // and enforces Sync (fdatasync barrier) or the configured Buffered policy.
    // Distinguishes appended from durable in AppendResult.
    AppendResult append_with(JournalEvent& ev, Durability durability);
    AppendResult append_durable(JournalEvent& ev) { return append_with(ev, Durability::Sync); }

    // Buffered convenience wrapper returning seq (0 on append failure).
    std::uint64_t append(JournalEvent& ev);
    bool maybe_sync(std::string* err = nullptr);  // the interval rule, for an idle tick
    bool sync(std::string* err = nullptr);

    std::uint64_t last_seq() const;
    std::uint64_t active_segment() const;
    std::size_t active_bytes() const;
    const JournalCounters& counters() const { return c_; }
    const std::filesystem::path& dir() const { return dir_; }

    // ---- files, for the compactor and for recovery ----
    static std::vector<std::uint64_t> segments(const std::filesystem::path& dir);  // ascending
    static std::filesystem::path segment_path(const std::filesystem::path& dir, std::uint64_t index);

    // Replays every good record in dir, in order, handing each to fn. Verifies
    // the length framing, the crc32c and the hash chain of each record; a
    // record that fails any check ends that segment's readable part and is
    // counted, never handed to fn as if it were valid. Idempotent: replaying
    // the same directory twice yields the same records and the same info.
    static ReplayInfo replay(const std::filesystem::path& dir, const EventFn& fn);

private:
    Journal() = default;
    bool rotate();
    void open_active(std::uint64_t index);

    std::filesystem::path dir_;
    JournalOptions opt_;
    JournalCounters c_;
    std::unique_ptr<core::FileLock> lock_;  // W13: kernel flock single-writer ownership
    int fd_ = -1;
    std::uint64_t active_ = 0;
    std::atomic<std::uint64_t> next_seq_{1};
    std::string last_digest_;          // digest of the last appended record; "" when none
    std::size_t active_bytes_ = 0, unsynced_ = 0;
    std::chrono::steady_clock::time_point first_unsynced_;
};

// ---- reconstruction: journal bytes back to task/node state ----
//
// The fold is a pure function of the record sequence, so replaying a journal
// twice reconstructs the same state (the W5 exit gate). A node that is still
// in flight when the journal ends — authorized, running, or holding a result
// that was never committed — is marked NeedsRecovery: the crash window of
// masterplan §7.3, where a side effect may have happened and must not be
// blindly repeated. Nodes that never started (Draft/Ready/Blocked) are left
// alone; there is nothing to recover.
struct NodeRecord {
    NodeState state = NodeState::Draft;
    std::uint64_t last_seq = 0;   // seq of the last event that touched this node
    std::string definition_digest;
    core::Json result;
    bool effect_uncertain = false;
};

struct TaskRecord {
    TaskState task_state = TaskState::Proposed;
    std::string revision;
    std::string workspace;
    std::string source_revision;
    std::string requested_outcome;
    std::vector<std::string> acceptance_criteria;
    std::uint64_t next_revision = 0;
    std::map<std::string, NodeRecord> nodes;   // node id -> record
    std::uint64_t last_seq = 0;
};

struct Reconstruction {
    std::map<std::string, TaskRecord> tasks;   // task id -> record
    ReplayInfo info;                           // how the records were read
    bool clean = true;                         // false when a segment ended on a bad record
};

// Replays dir and folds the good records into task/node state. Records whose
// schema a reader does not know are skipped and counted, never guessed at.
Reconstruction reconstruct(const std::filesystem::path& dir);

// A terminal proposal and the criterion records from its own verification round.
struct VerifiedRound {
    std::string graph_digest;
    std::string task_shape;
    std::string state;
    std::vector<std::string> tools;
    std::vector<std::string> criteria;
    std::vector<std::string> failed_criteria;
};
std::optional<VerifiedRound> verified_round(const std::filesystem::path& dir,
                                           const std::string& task_id, std::uint64_t terminal_seq);

}  // namespace execution
}  // namespace dd