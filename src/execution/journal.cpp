// W5 — the durable execution journal. See include/dd/execution/journal.hpp for
// the contract. Storage follows the design dd::learn proved: length-framed,
// crc32c-guarded segments, seq-ordered, one writer, no locking, plus a SHA-256
// chain over the canonical record bytes for tamper/order evidence.
#include "dd/execution/journal.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "dd/core/crc32c.hpp"
#include "dd/core/sha256.hpp"
#include "dd/execution/fsutil.hpp"

namespace fs = std::filesystem;

namespace dd {
namespace execution {
namespace {

// Frame layout: u32 len | u32 crc32c | u8 schema | u64 seq | payload.
// len counts schema+seq+payload; the crc covers those same len bytes.
constexpr std::size_t kFrameHeader = 4 + 4 + 1 + 8;
constexpr std::size_t kMaxRecordBody = 1 + 8 + kMaxRecordPayload;

std::uint32_t rd32(const char* p) {
    std::uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}
std::uint64_t rd64(const char* p) {
    std::uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
}

// Sorts an object's keys recursively so the canonical bytes of a record do not
// depend on the order its payload happened to be built in. Operates on a copy
// the caller already made (never mutates the caller's tree through shared children).
void sort_json_keys(core::Json& v) {
    if (v.type == core::Json::Obj) {
        std::sort(v.obj.begin(), v.obj.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        for (auto& kv : v.obj) sort_json_keys(*kv.second);
    } else if (v.type == core::Json::Arr) {
        for (auto& e : v.arr) sort_json_keys(*e);
    }
}

void frame_encode(std::string& out, std::uint64_t seq, std::string_view payload) {
    const std::uint32_t len = static_cast<std::uint32_t>(1 + 8 + payload.size());
    const std::size_t at = out.size();
    out.resize(at + 8);  // room for len + crc, filled after the body is known
    out.push_back(static_cast<char>(kJournalSchema));
    out.append(reinterpret_cast<const char*>(&seq), 8);
    out.append(payload);
    const std::uint32_t crc = core::crc32c(out.data() + at + 8, len);
    std::memcpy(&out[at], &len, 4);
    std::memcpy(&out[at + 4], &crc, 4);
}

const core::Json* jget(const core::Json& o, const char* k) { return core::json_get(o, k); }

bool jstr(const core::Json& o, const char* k, std::string& out) {
    const core::Json* v = jget(o, k);
    if (v == nullptr || v->type != core::Json::Str) return false;
    out = v->str;
    return true;
}

bool ju64(const core::Json& o, const char* k, std::uint64_t& out) {
    std::string s;
    if (!jstr(o, k, s)) return false;
    char* end = nullptr;
    const unsigned long long v = std::strtoull(s.c_str(), &end, 10);
    if (end == nullptr || *end != '\0') return false;
    out = v;
    return true;
}

// Decodes one record body ([schema u8][seq u64][canonical-json payload]) into
// ev. The frame's seq must match the payload's seq, or the frame and body were
// not written together. False on any malformed field.
bool parse_event(std::string_view payload, std::uint64_t frame_seq, JournalEvent& ev) {
    core::Json root;
    try {
        root = core::json_parse(std::string(payload));
    } catch (...) {
        return false;
    }
    if (root.type != core::Json::Obj) return false;
    std::uint64_t seq = 0;
    if (!ju64(root, "seq", seq)) return false;
    if (seq != frame_seq) return false;
    if (!ju64(root, "ts", ev.timestamp_ns)) return false;
    if (!jstr(root, "task", ev.task_id)) return false;
    if (!jstr(root, "node", ev.node_id)) return false;
    if (!jstr(root, "rev", ev.graph_revision)) return false;
    if (!jstr(root, "prev", ev.prev_digest)) return false;
    if (!jstr(root, "digest", ev.digest)) return false;
    std::string type_name;
    if (!jstr(root, "type", type_name)) return false;
    if (!event_type_from_name(type_name, ev.type)) return false;
    const core::Json* data = jget(root, "data");
    if (data == nullptr) return false;
    ev.seq = seq;
    ev.payload = core::json_deep_copy(*data);
    return true;
}

// The running hash-chain state across a replay: the digest of the last fully
// verified record ("" when none), and its seq.
struct ChainState {
    std::string prev_digest;
    std::uint64_t last_seq = 0;
};

// Walks one segment's bytes. Each record is verified in order — length framing,
// crc32c, schema, canonical parse, self-digest, chain link — and only a fully
// verified record reaches fn and is folded into `chain`. The walk stops at the
// first record that is not fully verified, or at a torn tail; nothing past a
// break is read or reported as valid. Returns the offset after the last verified
// record; *clean is false when the walk stopped early.
std::size_t scan_segment(const std::string& bytes, const EventFn& fn, ChainState& chain, bool* clean,
                         ReplayInfo& info) {
    std::size_t off = 0;
    while (off < bytes.size()) {
        if (bytes.size() - off < kFrameHeader) break;  // torn tail: header incomplete
        const std::uint32_t len = rd32(bytes.data() + off);
        if (len < 1 + 8 || len > kMaxRecordBody || bytes.size() - off - 8 < len) break;  // torn tail
        const char* body = bytes.data() + off + 8;
        if (core::crc32c(body, len) != rd32(bytes.data() + off + 4)) break;  // corrupt frame
        const std::uint8_t schema = static_cast<std::uint8_t>(body[0]);
        if (schema == 0) {
            ++info.undecodable;
            break;
        }
        if (schema > kJournalSchema) {
            ++info.newer;  // a record from a schema this reader does not know: controlled refusal
            break;
        }
        const std::uint64_t seq = rd64(body + 1);
        JournalEvent ev;
        if (!parse_event(std::string_view(body + 9, len - 9), seq, ev)) {
            ++info.undecodable;
            break;
        }
        if (core::sha256_hex(canonical_event_json(ev, false)) != ev.digest) {
            ++info.chain_broken;  // the record's own bytes do not hash to its digest
            break;
        }
        if (ev.prev_digest != chain.prev_digest) {
            ++info.chain_broken;  // it does not link to the record before it: reorder/substitute
            break;
        }
        ++info.records;
        info.last_seq = std::max(info.last_seq, seq);
        chain.prev_digest = ev.digest;
        chain.last_seq = seq;
        fn(ev);
        off += 8 + len;
    }
    *clean = off == bytes.size();
    // Whatever follows the last fully verified record is discarded — a torn tail,
    // a corrupt frame, or a chain that stops linking. Report it so a reader can
    // see how much of the segment could not be trusted.
    if (!*clean) info.torn_bytes += bytes.size() - off;
    return off;
}

}  // namespace

// ---- event vocabulary ----

const char* event_type_name(EventType t) {
    switch (t) {
        case EventType::TaskCreated: return "task_created";
        case EventType::GraphValidated: return "graph_validated";
        case EventType::GraphRejected: return "graph_rejected";
        case EventType::NodeAuthorized: return "node_authorized";
        case EventType::AuthorizationRefused: return "authorization_refused";
        case EventType::OperationIntent: return "operation_intent";
        case EventType::ProcessStarted: return "process_started";
        case EventType::OperationResult: return "operation_result";
        case EventType::ArtifactProduced: return "artifact_produced";
        case EventType::ArtifactHashRecorded: return "artifact_hash_recorded";
        case EventType::VerificationStarted: return "verification_started";
        case EventType::CheckPassed: return "check_passed";
        case EventType::CheckFailed: return "check_failed";
        case EventType::NodeCommitted: return "node_committed";
        case EventType::NodeFailed: return "node_failed";
        case EventType::NodeCancelled: return "node_cancelled";
        case EventType::RecoveryDecision: return "recovery_decision";
        case EventType::CompensationIntent: return "compensation_intent";
        case EventType::CompensationResult: return "compensation_result";
        case EventType::TaskTerminal: return "task_terminal";
        case EventType::GraphRevisionAccepted: return "graph_revision_accepted";
        case EventType::ExperimentProposed: return "experiment_proposed";
        case EventType::CandidateStarted: return "candidate_started";
        case EventType::CandidateFinished: return "candidate_finished";
        case EventType::ScorecardComputed: return "scorecard_computed";
        case EventType::PromotionDecided: return "promotion_decided";
        case EventType::RollbackPerformed: return "rollback_performed";
    }
    return "unknown";
}

bool event_type_from_name(std::string_view name, EventType& out) {
    static const struct {
        const char* name;
        EventType type;
    } kNames[] = {
        {"task_created", EventType::TaskCreated},
        {"graph_validated", EventType::GraphValidated},
        {"graph_rejected", EventType::GraphRejected},
        {"node_authorized", EventType::NodeAuthorized},
        {"authorization_refused", EventType::AuthorizationRefused},
        {"operation_intent", EventType::OperationIntent},
        {"process_started", EventType::ProcessStarted},
        {"operation_result", EventType::OperationResult},
        {"artifact_produced", EventType::ArtifactProduced},
        {"artifact_hash_recorded", EventType::ArtifactHashRecorded},
        {"verification_started", EventType::VerificationStarted},
        {"check_passed", EventType::CheckPassed},
        {"check_failed", EventType::CheckFailed},
        {"node_committed", EventType::NodeCommitted},
        {"node_failed", EventType::NodeFailed},
        {"node_cancelled", EventType::NodeCancelled},
        {"recovery_decision", EventType::RecoveryDecision},
        {"compensation_intent", EventType::CompensationIntent},
        {"compensation_result", EventType::CompensationResult},
        {"task_terminal", EventType::TaskTerminal},
        {"graph_revision_accepted", EventType::GraphRevisionAccepted},
        {"experiment_proposed", EventType::ExperimentProposed},
        {"candidate_started", EventType::CandidateStarted},
        {"candidate_finished", EventType::CandidateFinished},
        {"scorecard_computed", EventType::ScorecardComputed},
        {"promotion_decided", EventType::PromotionDecided},
        {"rollback_performed", EventType::RollbackPerformed},
    };
    for (const auto& e : kNames) {
        if (name == e.name) {
            out = e.type;
            return true;
        }
    }
    return false;
}

bool JournalEvent::valid(std::string* why) const {
    if (task_id.empty()) {
        if (why) *why = "event has no task id";
        return false;
    }
    // Every EventType enumerator has a name; an out-of-range value has none.
    std::string n(event_type_name(type));
    if (n == "unknown") {
        if (why) *why = "event has an unknown type";
        return false;
    }
    return true;
}

std::string canonical_event_json(const JournalEvent& ev, bool include_digest) {
    core::Json data = core::json_deep_copy(ev.payload);
    sort_json_keys(data);

    // Fixed key order, alphabetical. seq and ts are decimal strings: a JSON
    // double cannot hold ns-since-epoch exactly, and the digest must be stable.
    core::Json root = core::json_obj();
    core::obj_set(root, "data", data);
    core::obj_set(root, "digest", core::json_str(include_digest ? ev.digest : std::string{}));
    core::obj_set(root, "node", core::json_str(ev.node_id));
    core::obj_set(root, "prev", core::json_str(ev.prev_digest));
    core::obj_set(root, "rev", core::json_str(ev.graph_revision));
    core::obj_set(root, "seq", core::json_str(std::to_string(ev.seq)));
    core::obj_set(root, "task", core::json_str(ev.task_id));
    core::obj_set(root, "ts", core::json_str(std::to_string(ev.timestamp_ns)));
    core::obj_set(root, "type", core::json_str(event_type_name(ev.type)));
    return core::json_dump(root);
}

// ---- files ----

fs::path Journal::segment_path(const fs::path& dir, std::uint64_t index) {
    char name[40];
    std::snprintf(name, sizeof name, "seg-%08llu.jnl", static_cast<unsigned long long>(index));
    return dir / name;
}

std::vector<std::uint64_t> Journal::segments(const fs::path& dir) {
    std::vector<std::uint64_t> v;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::string n = e.path().filename().string();
        if (n.size() > 8 && n.compare(0, 4, "seg-") == 0 && n.compare(n.size() - 4, 4, ".jnl") == 0) {
            char* end = nullptr;
            const unsigned long long i = std::strtoull(n.c_str() + 4, &end, 10);
            if (end && std::strcmp(end, ".jnl") == 0) v.push_back(i);
        }
    }
    std::sort(v.begin(), v.end());
    return v;
}

// ---- collision-resistant task ids (W13) ----

std::string make_task_id(std::string_view prefix) {
    static std::atomic<std::uint64_t> seq_counter{0};
    const std::uint64_t seq = seq_counter.fetch_add(1, std::memory_order_relaxed);

    std::array<unsigned char, 16> rnd{};
    std::size_t got = 0;
    while (got < rnd.size()) {
        const ssize_t n = ::getrandom(rnd.data() + got, rnd.size() - got, 0);
        if (n > 0) {
            got += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    if (got < rnd.size()) {
        // Fallback if getrandom is unavailable: mix wall clock, steady clock, pid, seq.
        const std::uint64_t t1 = static_cast<std::uint64_t>(
            std::chrono::high_resolution_clock::now().time_since_epoch().count());
        const std::uint64_t t2 =
            (static_cast<std::uint64_t>(::getpid()) << 32) ^ (seq * 0x9e3779b97f4a7c15ULL);
        std::memcpy(rnd.data(), &t1, 8);
        std::memcpy(rnd.data() + 8, &t2, 8);
    }

    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(prefix.size() + 1 + 32 + 1 + 20);
    out.append(prefix);
    out.push_back('-');
    for (unsigned char b : rnd) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0fu]);
    }
    out.push_back('-');
    out.append(std::to_string(seq));
    return out;
}

// ---- open / recovery ----

std::unique_ptr<Journal> Journal::open(const fs::path& dir, JournalOptions opt, std::string* err) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        if (err) *err = "cannot create " + dir.string() + ": " + ec.message();
        return nullptr;
    }

    // W13: enforce single-writer ownership across threads AND processes via
    // non-blocking kernel flock on a sidecar lock file in the journal dir.
    auto lock = std::make_unique<core::FileLock>(dir / ".journal.lock", core::FileLock::try_lock_t{});
    if (!lock->held()) {
        if (err) *err = "journal directory is locked by another writer: " + dir.string();
        return nullptr;
    }

    auto j = std::unique_ptr<Journal>(new Journal);
    j->dir_ = dir;
    j->opt_ = std::move(opt);
    j->lock_ = std::move(lock);

    // Re-establish the hash chain from the last good record and cut a torn tail
    // off the segment that was being written when the process died. The chain
    // state and the last seq come out of this scan; nothing past a break is trusted.
    ChainState chain;
    ReplayInfo scan;
    const auto segs = segments(dir);
    std::string bytes;
    for (std::size_t i = 0; i < segs.size(); ++i) {
        const fs::path p = segment_path(dir, segs[i]);
        if (!fsx::read_file(p, bytes)) continue;
        bool clean = true;
        const std::size_t good = scan_segment(bytes, [](const JournalEvent&) {}, chain, &clean, scan);
        if (clean) continue;
        if (!j->opt_.repair_torn_tail) {
            if (err) *err = "cannot resume a journal with a damaged segment: " + p.string();
            return nullptr;
        }
        ++j->c_.bad_segments;
        if (i + 1 == segs.size()) {  // the active segment: truncate to its last good record
            if (::truncate(p.c_str(), static_cast<off_t>(good)) != 0) {
                if (err) *err = "cannot truncate " + p.string();
                return nullptr;
            }
            j->c_.torn_bytes += bytes.size() - good;
        }
    }

    j->next_seq_.store(chain.last_seq + 1, std::memory_order_relaxed);
    j->last_digest_ = std::move(chain.prev_digest);

    std::uint64_t index = segs.empty() ? 1 : segs.back();
    if (!segs.empty()) {
        std::error_code sec;
        const auto sz = fs::file_size(segment_path(dir, index), sec);
        if (!sec && sz >= opt.segment_bytes) ++index;  // a full segment is sealed: start the next
    }
    j->open_active(index);
    if (j->fd_ < 0) {
        if (err) *err = "cannot open the active segment of " + dir.string();
        return nullptr;
    }
    return j;
}

void Journal::open_active(std::uint64_t index) {
    const fs::path p = segment_path(dir_, index);
    fd_ = ::open(p.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    active_ = index;
    struct stat st;
    active_bytes_ = fd_ >= 0 && ::fstat(fd_, &st) == 0 ? static_cast<std::size_t>(st.st_size) : 0;
    if (fd_ >= 0 && !fsx::sync_dir(dir_)) ++c_.sync_errors;
}

bool Journal::rotate() {
    if (!sync()) return false;
    if (fd_ >= 0) ::close(fd_);
    open_active(active_ + 1);
    if (fd_ < 0) return false;
    ++c_.rotations;
    return true;
}

// ---- append ----

AppendResult Journal::append_with(JournalEvent& ev, Durability durability) {
    AppendResult res;
    std::string why;
    if (!ev.valid(&why)) {
        ++c_.write_errors;
        res.error = why;
        return res;
    }
    if (fd_ < 0) {
        ++c_.write_errors;
        res.error = "journal segment is closed";
        return res;
    }
    const std::uint64_t seq = next_seq_.load(std::memory_order_relaxed);
    ev.seq = seq;
    ev.prev_digest = last_digest_;
    ev.digest = core::sha256_hex(canonical_event_json(ev, false));

    const std::string payload = canonical_event_json(ev, true);
    if (payload.size() > kMaxRecordPayload) {
        ++c_.write_errors;  // a record is bounded metadata; large outputs go to the artifact store
        res.error = "record payload exceeds kMaxRecordPayload";
        return res;
    }

    std::string frame;
    frame.reserve(kFrameHeader + payload.size());
    frame_encode(frame, seq, payload);
    if (active_bytes_ > 0 && active_bytes_ + frame.size() > opt_.segment_bytes && !rotate()) {
        ++c_.write_errors;
        res.error = "journal segment rotation failed";
        return res;
    }

    bool wrote = false;
    int write_err = 0;
    if (opt_.write_fn) {
        write_err = opt_.write_fn(fd_, frame.data(), frame.size());
        wrote = (write_err == 0);
    } else {
        wrote = fsx::write_all(fd_, frame.data(), frame.size());
        if (!wrote) write_err = errno;
    }
    if (!wrote) {
        // A partial write leaves a torn record the next open cuts; stop writing behind it.
        ::close(fd_);
        fd_ = -1;
        ++c_.write_errors;
        res.error = std::string("journal write failed: ") +
                    (write_err ? std::strerror(write_err) : "I/O error");
        return res;
    }

    const auto pending_before = unsynced_;
    active_bytes_ += frame.size();
    if (unsynced_++ == 0) first_unsynced_ = std::chrono::steady_clock::now();
    ++c_.appended;
    next_seq_.store(seq + 1, std::memory_order_relaxed);
    last_digest_ = ev.digest;
    res.seq = seq;
    res.appended = true;

    if (durability == Durability::Sync) {
        std::string sync_err;
        if (sync(&sync_err)) {
            res.durable = true;
        } else {
            res.durable = false;
            res.error = sync_err;
            // A terminal success that could not be synced must not be replayed as
            // acknowledged success. Drop only the frame written by this call.
            if (ev.type == EventType::TaskTerminal &&
                ::ftruncate(fd_, static_cast<off_t>(active_bytes_ - frame.size())) == 0) {
                active_bytes_ -= frame.size();
                unsynced_ = pending_before;
                next_seq_.store(seq, std::memory_order_relaxed);
                last_digest_ = ev.prev_digest;
                res.appended = false;
                res.seq = 0;
            }
        }
        return res;
    }

    if (unsynced_ >= opt_.sync_records) {
        std::string sync_err;
        res.durable = sync(&sync_err);
        if (!res.durable) res.error = sync_err;
    } else {
        std::string sync_err;
        const bool synced = maybe_sync(&sync_err);
        res.durable = (unsynced_ == 0 && synced);
        if (!synced) res.error = sync_err;
    }
    return res;
}

std::uint64_t Journal::append(JournalEvent& ev) {
    const AppendResult res = append_with(ev, Durability::Buffered);
    return res.appended ? res.seq : 0;
}

bool Journal::maybe_sync(std::string* err) {
    if (unsynced_ > 0 && std::chrono::steady_clock::now() - first_unsynced_ >= opt_.sync_interval)
        return sync(err);
    return true;
}

bool Journal::sync(std::string* err) {
    if (unsynced_ == 0) return true;
    if (fd_ < 0) {
        if (err) *err = "journal segment is closed";
        return false;
    }
    // W13: a failed fdatasync does NOT clear unsynced_ and does NOT report
    // success. Callers requiring durability fail closed.
    int rc = 0;
    if (opt_.sync_fn) {
        rc = opt_.sync_fn(fd_);
    } else if (::fdatasync(fd_) != 0) {
        rc = errno;
    }
    if (rc != 0) {
        ++c_.sync_errors;
        if (err) *err = std::string("fdatasync failed: ") + std::strerror(rc);
        return false;
    }
    unsynced_ = 0;
    ++c_.syncs;
    return true;
}

std::uint64_t Journal::last_seq() const { return next_seq_.load(std::memory_order_relaxed) - 1; }
std::uint64_t Journal::active_segment() const { return active_; }
std::size_t Journal::active_bytes() const { return active_bytes_; }

Journal::~Journal() {
    if (fd_ >= 0) {
        sync();
        ::close(fd_);
    }
}

// ---- replay ----

ReplayInfo Journal::replay(const fs::path& dir, const EventFn& fn) {
    ReplayInfo info;
    ChainState chain;
    std::string bytes;
    for (const std::uint64_t idx : segments(dir)) {
        if (!fsx::read_file(segment_path(dir, idx), bytes)) {
            ++info.bad_segments;
            break;
        }
        bool clean = true;
        scan_segment(bytes, fn, chain, &clean, info);
        if (!clean) ++info.bad_segments;
    }
    return info;
}

// ---- reconstruction ----

namespace {

// The state an event puts its node in. The journal is the source of truth: the
// live executor (W6) only ever recorded transitions its own state machine
// allowed, so reflecting the recorded events reproduces the state the executor
// had. Returns false for events that carry no node-state change.
bool node_state_for(EventType t, NodeState& out) {
    switch (t) {
        case EventType::NodeAuthorized: out = NodeState::Authorized; return true;
        case EventType::AuthorizationRefused: out = NodeState::BlockedForOperator; return true;
        case EventType::OperationIntent: out = NodeState::Running; return true;
        case EventType::ProcessStarted: out = NodeState::Running; return true;
        case EventType::OperationResult: out = NodeState::ResultRecorded; return true;
        case EventType::VerificationStarted: out = NodeState::Verifying; return true;
        case EventType::CheckPassed: out = NodeState::Verified; return true;
        case EventType::CheckFailed: out = NodeState::Failed; return true;
        case EventType::NodeCommitted: out = NodeState::Committed; return true;
        case EventType::NodeFailed: out = NodeState::Failed; return true;
        case EventType::NodeCancelled: out = NodeState::Cancelled; return true;
        case EventType::RecoveryDecision: out = NodeState::NeedsRecovery; return true;
        default: return false;
    }
}

// W10: whether `to` is reachable from `from` by legal task transitions. The
// executor walks the machine in memory (Validated -> Running -> Verifying ->
// terminal) but the journal only records the terminal state; a terminal record
// that names a state reachable from the recorded state is authoritative about
// where the executor landed. Bounded search -- the machine has ten states.
bool task_state_reaches(TaskState from, TaskState to) {
    constexpr int kStates = 10;  // TaskState has exactly ten enumerators
    std::array<bool, kStates> seen{};
    std::vector<TaskState> frontier{from};
    seen[static_cast<int>(from)] = true;
    for (int depth = 0; depth < 8 && !frontier.empty(); ++depth) {
        std::vector<TaskState> next;
        for (TaskState s : frontier) {
            for (int t = 0; t < kStates; ++t) {
                const TaskState cand = static_cast<TaskState>(t);
                if (seen[static_cast<int>(cand)] || !task_transition_ok(s, cand)) continue;
                if (cand == to) return true;
                seen[static_cast<int>(cand)] = true;
                next.push_back(cand);
            }
        }
        frontier = std::move(next);
    }
    return false;
}

void apply_event(TaskRecord& t, const JournalEvent& ev) {
    t.last_seq = std::max(t.last_seq, ev.seq);
    switch (ev.type) {
        case EventType::TaskCreated:
            t.task_state = TaskState::Proposed;
            return;
        case EventType::GraphRevisionAccepted:
            if (const auto* v = jget(ev.payload, "revision_number");
                v && v->type == core::Json::Num && v->num >= 0 && v->num < 0xffffffffu)
                t.next_revision = static_cast<std::uint64_t>(v->num) + 1;
            return;
        case EventType::GraphValidated: {
            t.revision = ev.graph_revision;
            if (const auto* v = jget(ev.payload, "workspace"); v && v->type == core::Json::Str)
                t.workspace = v->str;
            if (const auto* v = jget(ev.payload, "source_revision"); v && v->type == core::Json::Str)
                t.source_revision = v->str;
            if (const auto* v = jget(ev.payload, "requested_outcome"); v && v->type == core::Json::Str)
                t.requested_outcome = v->str;
            if (const auto* v = jget(ev.payload, "criteria"); v && v->type == core::Json::Arr) {
                t.acceptance_criteria.clear();
                for (const auto& criterion : v->arr)
                    if (criterion && criterion->type == core::Json::Str)
                        t.acceptance_criteria.push_back(criterion->str);
            }
            if (const auto* v = jget(ev.payload, "node_definitions"); v && v->type == core::Json::Obj) {
                std::map<std::string, NodeRecord> active;
                for (const auto& [id, def] : v->obj) {
                    const auto previous = t.nodes.find(id);
                    auto& node = active[id];
                    if (previous != t.nodes.end() && previous->second.state == NodeState::Committed) {
                        node = previous->second;
                    } else {
                        const auto* digest = jget(*def, "digest");
                        if (digest && digest->type == core::Json::Str) node.definition_digest = digest->str;
                        const auto* ready = jget(*def, "ready");
                        node.state = ready && ready->b ? NodeState::Ready : NodeState::Blocked;
                        node.last_seq = ev.seq;
                    }
                }
                t.nodes = std::move(active);
            }
            if (task_transition_ok(t.task_state, TaskState::Validated)) t.task_state = TaskState::Validated;
            return;
        }
        case EventType::TaskTerminal: {
            // The terminal state the executor reached, when the record names it.
            const core::Json* s = jget(ev.payload, "state");
            std::string name;
            if (s != nullptr && s->type == core::Json::Str) name = s->str;
            TaskState want;
            if (name == "succeeded") want = TaskState::Succeeded;
            else if (name == "failed") want = TaskState::Failed;
            else if (name == "cancelled") want = TaskState::Cancelled;
            else if (name == "partial") want = TaskState::Partial;
            else if (name == "needs_recovery") want = TaskState::NeedsRecovery;
            else if (name == "blocked_for_operator") want = TaskState::BlockedForOperator;
            else return;
            if (task_transition_ok(t.task_state, want)) {
                t.task_state = want;
                return;
            }
            // W10: the executor walked the machine in memory but the journal
            // records only the terminal state. When the named state is
            // reachable from the recorded state by legal transitions, the fold
            // advances to it: the record is authoritative about where the
            // executor landed and the machine fixes the route -- nothing is
            // guessed. An unreachable name (e.g. a terminal state that cannot
            // lead to another) leaves the fold where the records put it.
            if (task_state_reaches(t.task_state, want)) t.task_state = want;
            return;
        }
        default:
            break;
    }
    NodeState want;
    if (ev.node_id.empty()) return;
    if (!node_state_for(ev.type, want)) return;
    NodeRecord& n = t.nodes[ev.node_id];
    n.last_seq = ev.seq;
    n.state = want;
    if (ev.type == EventType::OperationResult) {
        if (const auto* result = jget(ev.payload, "result")) n.result = *result;
    }
    if (const auto* uncertain = jget(ev.payload, "effect_uncertain");
        uncertain && uncertain->type == core::Json::Bool && uncertain->b) {
        n.effect_uncertain = true;
        n.state = NodeState::NeedsRecovery;
    }
}

}  // namespace

Reconstruction reconstruct(const fs::path& dir) {
    Reconstruction r;
    std::vector<JournalEvent> events;
    r.info = Journal::replay(dir, [&](const JournalEvent& ev) { events.push_back(ev); });
    r.clean = r.info.bad_segments == 0 && r.info.chain_broken == 0 &&
              r.info.undecodable == 0 && r.info.newer == 0;

    for (const auto& ev : events) {
        TaskRecord& t = r.tasks[ev.task_id];
        apply_event(t, ev);
    }

    // The crash window (masterplan §7.3): a node still in flight when the
    // journal ends — authorized, running, or holding a result that was never
    // committed — may have had its side effect happen. Mark it NeedsRecovery so
    // it is never blindly repeated. Nodes that never started are left alone.
    for (auto& [task_id, t] : r.tasks) {
        for (auto& [node_id, n] : t.nodes) {
            switch (n.state) {
                case NodeState::Authorized:
                case NodeState::Running:
                case NodeState::ResultRecorded:
                case NodeState::Verifying:
                case NodeState::Verified:
                    if (node_transition_ok(n.state, NodeState::NeedsRecovery)) n.state = NodeState::NeedsRecovery;
                    break;
                default:
                    break;
            }
        }
    }
    return r;
}

std::optional<VerifiedRound> verified_round(const fs::path& dir, const std::string& task_id,
                                             std::uint64_t terminal_seq) {
    if (!terminal_seq || dir.filename() != task_id) return std::nullopt;
    VerifiedRound round;
    std::string verification_id;
    std::vector<std::string> observed;
    bool valid = false;
    const auto replay = Journal::replay(dir, [&](const JournalEvent& ev) {
        if (ev.task_id != task_id || ev.seq > terminal_seq || !ev.node_id.empty()) return;
        const auto text = [&](const char* key) {
            const auto* v = jget(ev.payload, key);
            return v && v->type == core::Json::Str ? v->str : std::string{};
        };
        if (ev.type == EventType::TaskCreated) {
            round = {};
            verification_id.clear();
            observed.clear();
        } else if (ev.type == EventType::VerificationStarted && text("verifier") == "task_criteria") {
            verification_id = text("verification_id");
            const auto* checks = jget(ev.payload, "checks");
            if (checks && checks->type == core::Json::Arr) {
                for (const auto& c : checks->arr)
                    if (c && c->type == core::Json::Str) round.criteria.push_back(c->str);
            }
        } else if ((ev.type == EventType::CheckPassed || ev.type == EventType::CheckFailed) &&
                   !verification_id.empty() && text("verification_id") == verification_id) {
            observed.push_back(text("criterion"));
            if (ev.type == EventType::CheckFailed) round.failed_criteria.push_back(observed.back());
        } else if (ev.seq == terminal_seq && ev.type == EventType::TaskTerminal) {
            round.state = text("state");
            round.graph_digest = text("graph_digest");
            round.task_shape = text("task_shape");
            const auto* tools = jget(ev.payload, "tools");
            if (tools && tools->type == core::Json::Arr) {
                for (const auto& tool : tools->arr)
                    if (tool && tool->type == core::Json::Str) round.tools.push_back(tool->str);
            }
            valid = !round.criteria.empty() && round.criteria == observed &&
                    verification_id == round.graph_digest + ":task-v" &&
                    !round.task_shape.empty() &&
                    ((round.state == "succeeded" && round.failed_criteria.empty()) ||
                     ((round.state == "partial" || round.state == "failed") &&
                      !round.failed_criteria.empty()));
        }
    });
    if (!valid || replay.bad_segments || replay.chain_broken || replay.undecodable || replay.newer)
        return std::nullopt;
    return round;
}

}  // namespace execution
}  // namespace dd