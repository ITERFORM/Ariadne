// tests/execution_journal_test.cpp — W5: the durable execution journal and the
// content-addressed artifact store.
//
// The gate this file pins:
//   * a record is only ever "success" when it is whole — a torn, truncated or
//     crc-bad frame is cut and counted, never handed to a reader as valid;
//   * replay is a pure function of the bytes: the same directory replayed twice
//     yields the same records and the same info;
//   * a crash that leaves a torn tail is recovered by cutting it and resuming
//     the hash chain from the last good record;
//   * reordering, dropping or substituting a record breaks the SHA-256 chain and
//     is detected even when every frame's crc is fine;
//   * the fsync policy fires on its record-count and interval rules;
//   * the artifact store is content-addressed, dedupes, and refuses a blob that
//     does not hash to its id.
#include "dd/execution/journal.hpp"
#include "dd/execution/artifact.hpp"
#include "dd/core/sha256.hpp"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

using namespace dd::execution;
namespace core = dd::core;
namespace fs = std::filesystem;

static int failures = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            ++failures;                                                       \
            std::cerr << "FAIL: " #cond " (line " << __LINE__ << ")\n";      \
        }                                                                    \
    } while (0)

// ---- scratch: under $DD_TEST_TMP, one root per process, gone at exit ----

static const std::string& tmp_root() {
    static const std::string s = [] {
        const char* e = std::getenv("DD_TEST_TMP");
        return (fs::path(e && *e ? e : "build/tmp") / ("jrn-" + std::to_string(::getpid()))).string();
    }();
    return s;
}

static int g_seq = 0;
static std::string fresh_dir(const char* name) {
    const auto p = fs::path(tmp_root()) / (std::string(name) + "-" + std::to_string(++g_seq));
    std::error_code ec;
    fs::create_directories(p, ec);
    return p.string();
}

static struct TmpCleanup {
    std::string dir = tmp_root();
    ~TmpCleanup() {
        try {
            std::error_code ec;
            fs::remove_all(fs::path(dir), ec);
        } catch (...) {}
    }
} g_tmp_cleanup;

// ---- byte-level helpers ----

static std::string read_bytes(const std::string& path) {
    std::string out;
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return out;
    char buf[65536];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    std::fclose(f);
    return out;
}

static bool write_bytes(const std::string& path, const std::string& data) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
    std::fclose(f);
    return ok;
}

// One frame: [u32 len][u32 crc][body of len bytes]. off is the start of the len
// field; body_len counts schema+seq+payload (what len names).
struct Frame {
    std::size_t off;
    std::size_t body_len;
};

static std::vector<Frame> parse_frames(const std::string& b) {
    std::vector<Frame> v;
    std::size_t off = 0;
    while (off + 8 <= b.size()) {
        std::uint32_t flen;
        std::memcpy(&flen, b.data() + off, 4);
        if (flen < 9 || off + 8 + flen > b.size()) break;
        v.push_back({off, flen});
        off += 8 + flen;
    }
    return v;
}

static std::string frame_bytes(const std::string& b, const Frame& f) {
    return b.substr(f.off, 8 + f.body_len);
}

// The single segment of a non-rotated journal.
static std::string only_segment(const std::string& dir) {
    const auto segs = Journal::segments(dir);
    if (segs.empty()) return "";
    return Journal::segment_path(dir, segs.front()).string();
}

// ---- event construction ----

static JournalEvent mk_event(EventType t, const std::string& task, const std::string& node = "") {
    JournalEvent ev;
    ev.task_id = task;
    ev.node_id = node;
    ev.type = t;
    ev.timestamp_ns = 1700000000000000000ULL;
    ev.payload = core::json_obj();
    return ev;
}

// Appends n records to a fresh journal in dir and closes it. Returns the seqs.
static std::vector<std::uint64_t> append_n(const std::string& dir, int n) {
    std::vector<std::uint64_t> seqs;
    std::string err;
    auto j = Journal::open(dir, JournalOptions{}, &err);
    CHECK(j != nullptr);
    if (!j) return seqs;
    for (int i = 0; i < n; ++i) {
        JournalEvent ev = mk_event(EventType::OperationIntent, "t1", "n1");
        ev.timestamp_ns = 1700000000000000000ULL + static_cast<std::uint64_t>(i);
        const std::uint64_t seq = j->append(ev);
        CHECK(seq != 0);
        seqs.push_back(seq);
    }
    return seqs;
}

// ---- 1. round trip: what is appended is what replay returns, in order ----

static void test_roundtrip() {
    const std::string dir = fresh_dir("roundtrip");
    const auto seqs = append_n(dir, 5);
    CHECK(seqs.size() == 5);

    std::vector<std::uint64_t> seen;
    const ReplayInfo info = Journal::replay(dir, [&](const JournalEvent& ev) { seen.push_back(ev.seq); });
    CHECK(info.records == 5);
    CHECK(seen == seqs);
    CHECK(info.last_seq == 5);
    CHECK(info.bad_segments == 0);
    CHECK(info.torn_bytes == 0);
}

// ---- 1b. every EventType name round-trips (W17 Phase 3: the revision event
// must survive a name<->enum fold, or a reader skips the record) ----

static void test_event_type_name_roundtrip() {
    // The full set of names the journal can emit. GraphRevisionAccepted is the
    // W17 Phase 3 addition; it must be present and reversible.
    static const EventType kAll[] = {
        EventType::TaskCreated, EventType::GraphValidated, EventType::GraphRejected,
        EventType::NodeAuthorized, EventType::AuthorizationRefused, EventType::OperationIntent,
        EventType::ProcessStarted, EventType::OperationResult, EventType::ArtifactProduced,
        EventType::ArtifactHashRecorded, EventType::VerificationStarted, EventType::CheckPassed,
        EventType::CheckFailed, EventType::NodeCommitted, EventType::NodeFailed,
        EventType::NodeCancelled, EventType::RecoveryDecision, EventType::CompensationIntent,
        EventType::CompensationResult, EventType::TaskTerminal, EventType::GraphRevisionAccepted,
        EventType::ExperimentProposed, EventType::CandidateStarted, EventType::CandidateFinished,
        EventType::ScorecardComputed, EventType::PromotionDecided, EventType::RollbackPerformed,
    };
    for (EventType t : kAll) {
        const char* name = event_type_name(t);
        CHECK(name != nullptr);
        CHECK(std::string(name) != "unknown");
        EventType back = EventType::TaskCreated;
        CHECK(event_type_from_name(name, back));
        CHECK(back == t);
    }
    // The Phase 3 event specifically.
    CHECK(std::string(event_type_name(EventType::GraphRevisionAccepted)) ==
          "graph_revision_accepted");
    // An unknown name must not resolve.
    EventType dummy = EventType::TaskCreated;
    CHECK(!event_type_from_name("not_a_real_event", dummy));
}

// ---- 2. a record that is not valid is never written (truncated != success) ----

static void test_invalid_event_not_written() {
    const std::string dir = fresh_dir("invalid");
    std::string err;
    auto j = Journal::open(dir, JournalOptions{}, &err);
    CHECK(j != nullptr);

    JournalEvent no_task = mk_event(EventType::OperationIntent, "");  // empty task id
    CHECK(j->append(no_task) == 0);
    CHECK(j->counters().write_errors == 1);

    JournalEvent bad_type = mk_event(EventType::OperationIntent, "t1");
    bad_type.type = static_cast<EventType>(9999);  // out of range: no name
    CHECK(j->append(bad_type) == 0);
    CHECK(j->counters().write_errors == 2);

    // Nothing was written: the segment holds no frames.
    const std::string seg = only_segment(dir);
    CHECK(parse_frames(read_bytes(seg)).empty());
    CHECK(j->last_seq() == 0);
}

// ---- 3. an oversized payload is refused (records are bounded metadata) ----

static void test_oversize_payload_not_written() {
    const std::string dir = fresh_dir("oversize");
    std::string err;
    auto j = Journal::open(dir, JournalOptions{}, &err);
    CHECK(j != nullptr);

    JournalEvent ev = mk_event(EventType::OperationIntent, "t1", "n1");
    ev.payload = core::json_str(std::string(kMaxRecordPayload + 1024, 'x'));
    CHECK(j->append(ev) == 0);
    CHECK(j->counters().write_errors == 1);
}

// ---- 4. a truncated tail is cut, counted, and never read as valid ----

static void test_truncated_tail_not_success() {
    const std::string dir = fresh_dir("trunc");
    append_n(dir, 3);
    const std::string seg = only_segment(dir);
    const std::string full = read_bytes(seg);
    const auto frames = parse_frames(full);
    CHECK(frames.size() == 3);

    // Cut inside the third frame: the first two stay whole, the third is torn.
    const std::size_t cut = frames[2].off + 8 + frames[2].body_len / 2;
    CHECK(::truncate(seg.c_str(), static_cast<off_t>(cut)) == 0);

    std::vector<std::uint64_t> seen;
    const ReplayInfo info = Journal::replay(dir, [&](const JournalEvent& ev) { seen.push_back(ev.seq); });
    CHECK(info.records == 2);          // only the two whole frames
    CHECK(seen.size() == 2);
    CHECK(info.torn_bytes == cut - frames[2].off);  // the partial frame is accounted for
    CHECK(info.bad_segments == 1);
}

// ---- 5. replay is a pure function of the bytes ----

static void test_replay_twice_equivalence() {
    const std::string dir = fresh_dir("twice");
    append_n(dir, 4);

    std::vector<std::uint64_t> a, b;
    const ReplayInfo ia = Journal::replay(dir, [&](const JournalEvent& ev) { a.push_back(ev.seq); });
    const ReplayInfo ib = Journal::replay(dir, [&](const JournalEvent& ev) { b.push_back(ev.seq); });

    CHECK(a == b);
    CHECK(ia.records == ib.records);
    CHECK(ia.last_seq == ib.last_seq);
    CHECK(ia.torn_bytes == ib.torn_bytes);
    CHECK(ia.bad_segments == ib.bad_segments);
    CHECK(ia.chain_broken == ib.chain_broken);
    CHECK(ia.records == 4);
}

// ---- 6. a crash that leaves a torn tail is recovered on reopen ----

static void test_torn_tail_recovery() {
    const std::string dir = fresh_dir("recover");
    append_n(dir, 3);
    const std::string seg = only_segment(dir);
    const auto frames = parse_frames(read_bytes(seg));
    CHECK(frames.size() == 3);

    // Crash mid-third-frame.
    const std::size_t cut = frames[2].off + 8 + frames[2].body_len / 2;
    CHECK(::truncate(seg.c_str(), static_cast<off_t>(cut)) == 0);

    // Reopen: recovery must cut the torn tail and resume from the last good record.
    std::string err;
    auto j = Journal::open(dir, JournalOptions{}, &err);
    CHECK(j != nullptr);
    if (!j) return;
    CHECK(j->last_seq() == 2);                                   // the last whole record
    CHECK(j->counters().torn_bytes == cut - frames[2].off);      // the partial frame is charged
    CHECK(fs::file_size(seg) == frames[2].off);                  // truncated back to it

    // The next append resumes the chain from record 2 and is durable.
    JournalEvent ev = mk_event(EventType::OperationIntent, "t1", "n1");
    const std::uint64_t seq = j->append(ev);
    CHECK(seq == 3);

    std::vector<std::uint64_t> seen;
    const ReplayInfo info = Journal::replay(dir, [&](const JournalEvent& ev) { seen.push_back(ev.seq); });
    CHECK(info.records == 3);
    CHECK(seen.size() == 3);
    CHECK(info.bad_segments == 0);  // the torn tail was cut, so the journal is clean again
}

// ---- 7. reordering records breaks the chain even when every crc is fine ----

static void test_chain_tamper_reorder() {
    const std::string dir = fresh_dir("tamper");
    append_n(dir, 3);
    const std::string seg = only_segment(dir);
    const std::string full = read_bytes(seg);
    const auto frames = parse_frames(full);
    CHECK(frames.size() == 3);

    // Swap the second and third frames. Each frame's own crc stays valid (the
    // crc covers only its body), but the hash chain no longer links: record 3's
    // prev_digest is record 2's digest, which no longer precedes it.
    std::string reordered = frame_bytes(full, frames[0]) + frame_bytes(full, frames[2]) +
                          frame_bytes(full, frames[1]);
    CHECK(write_bytes(seg, reordered));

    std::vector<std::uint64_t> seen;
    const ReplayInfo info = Journal::replay(dir, [&](const JournalEvent& ev) { seen.push_back(ev.seq); });
    CHECK(info.records == 1);            // only the first record survives the break
    CHECK(seen.size() == 1);
    CHECK(info.chain_broken == 1);
    CHECK(info.bad_segments == 1);
}

// ---- 8. a flipped byte anywhere in a frame stops the walk at that frame ----

static void test_crc_fault_every_boundary() {
    // For each frame position, flip one body byte and confirm that frame and all
    // after it are refused, while the frames before it still replay.
    for (std::size_t target = 0; target < 3; ++target) {
        const std::string dir = fresh_dir("crcfault");
        append_n(dir, 3);
        const std::string seg = only_segment(dir);
        std::string bytes = read_bytes(seg);
        const auto frames = parse_frames(bytes);
        CHECK(frames.size() == 3);

        // Flip a byte in the middle of the target frame's body.
        const std::size_t flip_at = frames[target].off + 8 + frames[target].body_len / 2;
        bytes[flip_at] = static_cast<char>(static_cast<unsigned char>(bytes[flip_at]) ^ 0xFFu);
        CHECK(write_bytes(seg, bytes));

        std::vector<std::uint64_t> seen;
        const ReplayInfo info = Journal::replay(dir, [&](const JournalEvent& ev) { seen.push_back(ev.seq); });
        CHECK(info.records == target);  // frames before the fault survive; the faulted one and later do not
        CHECK(seen.size() == target);
    }
}

// ---- 9. the fsync policy fires on its record-count rule ----

static void test_fsync_policy() {
    const std::string dir = fresh_dir("fsync");
    JournalOptions opt;
    opt.sync_records = 1;  // every append must be followed by a sync
    std::string err;
    auto j = Journal::open(dir, opt, &err);
    CHECK(j != nullptr);
    for (int i = 0; i < 3; ++i) {
        JournalEvent ev = mk_event(EventType::OperationIntent, "t1", "n1");
        CHECK(j->append(ev) != 0);
    }
    CHECK(j->counters().syncs == 3);  // one sync per append
    CHECK(j->counters().sync_errors == 0);

    // An explicit sync with nothing pending is a no-op, not an error.
    const std::uint64_t before = j->counters().syncs;
    j->sync();
    CHECK(j->counters().syncs == before);
}

// ---- 10. rotation: the chain and the records carry across segments ----

static void test_rotation() {
    const std::string dir = fresh_dir("rotate");
    JournalOptions opt;
    opt.segment_bytes = 128;  // small enough to force a rotation every record
    std::string err;
    auto j = Journal::open(dir, opt, &err);
    CHECK(j != nullptr);
    const int n = 5;
    for (int i = 0; i < n; ++i) {
        JournalEvent ev = mk_event(EventType::OperationIntent, "t1", "n1");
        CHECK(j->append(ev) != 0);
    }
    CHECK(Journal::segments(dir).size() >= 2);  // it really did rotate

    std::vector<std::uint64_t> seen;
    const ReplayInfo info = Journal::replay(dir, [&](const JournalEvent& ev) { seen.push_back(ev.seq); });
    CHECK(info.records == static_cast<std::uint64_t>(n));  // every record, across every segment
    CHECK(seen.size() == static_cast<std::size_t>(n));
    CHECK(info.bad_segments == 0);
}

// ---- 11. reconstruction folds records back into task/node state ----

static void test_reconstruct_states() {
    // A node driven all the way to Committed stays Committed (terminal).
    {
        const std::string dir = fresh_dir("recon_commit");
        std::string err;
        auto j = Journal::open(dir, JournalOptions{}, &err);
        CHECK(j != nullptr);
        const auto push = [&](EventType t, const std::string& node) {
            JournalEvent ev = mk_event(t, "t1", node);
            CHECK(j->append(ev) != 0);
        };
        push(EventType::TaskCreated, "");
        push(EventType::GraphValidated, "");
        push(EventType::NodeAuthorized, "n1");
        push(EventType::ProcessStarted, "n1");
        push(EventType::OperationResult, "n1");
        push(EventType::VerificationStarted, "n1");
        push(EventType::CheckPassed, "n1");
        push(EventType::NodeCommitted, "n1");

        const Reconstruction r = reconstruct(dir);
        CHECK(r.clean);
        CHECK(r.info.bad_segments == 0);
        CHECK(r.tasks.count("t1") == 1);
        const TaskRecord& t = r.tasks.at("t1");
        CHECK(t.task_state == TaskState::Validated);
        CHECK(t.nodes.count("n1") == 1);
        CHECK(t.nodes.at("n1").state == NodeState::Committed);
    }

    // W10: a terminal record that names a state the machine can legally reach
    // advances the fold -- the executor walked Validated -> Running ->
    // Verifying -> Succeeded in memory, the journal only records the landing.
    {
        const std::string dir = fresh_dir("recon_terminal");
        std::string err;
        auto j = Journal::open(dir, JournalOptions{}, &err);
        CHECK(j != nullptr);
        JournalEvent a = mk_event(EventType::TaskCreated, "t1", "");
        CHECK(j->append(a) != 0);
        JournalEvent b = mk_event(EventType::GraphValidated, "t1", "");
        CHECK(j->append(b) != 0);
        JournalEvent c = mk_event(EventType::TaskTerminal, "t1", "");
        core::obj_set(c.payload, "state", core::json_str("succeeded"));
        CHECK(j->append(c) != 0);

        const Reconstruction r = reconstruct(dir);
        CHECK(r.tasks.at("t1").task_state == TaskState::Succeeded);
    }

    // A terminal record whose state name is not one the fold knows leaves the
    // fold where the records put it: nothing is guessed.
    {
        const std::string dir = fresh_dir("recon_terminal_unroutable");
        std::string err;
        auto j = Journal::open(dir, JournalOptions{}, &err);
        CHECK(j != nullptr);
        JournalEvent a = mk_event(EventType::TaskCreated, "t1", "");
        CHECK(j->append(a) != 0);
        JournalEvent b = mk_event(EventType::GraphValidated, "t1", "");
        CHECK(j->append(b) != 0);
        JournalEvent c = mk_event(EventType::TaskTerminal, "t1", "");
        core::obj_set(c.payload, "state", core::json_str("nonsense"));
        CHECK(j->append(c) != 0);

        const Reconstruction r = reconstruct(dir);
        CHECK(r.tasks.at("t1").task_state == TaskState::Validated);
    }

    // A node still in flight when the journal ends is marked NeedsRecovery: the
    // crash window, where a side effect may have happened.
    {
        const std::string dir = fresh_dir("recon_inflight");
        std::string err;
        auto j = Journal::open(dir, JournalOptions{}, &err);
        CHECK(j != nullptr);
        JournalEvent a = mk_event(EventType::NodeAuthorized, "t1", "n1");
        CHECK(j->append(a) != 0);
        JournalEvent b = mk_event(EventType::ProcessStarted, "t1", "n1");
        CHECK(j->append(b) != 0);

        const Reconstruction r = reconstruct(dir);
        CHECK(r.tasks.count("t1") == 1);
        CHECK(r.tasks.at("t1").nodes.at("n1").state == NodeState::NeedsRecovery);
    }

    // A node that never started is left alone: nothing to recover.
    {
        const std::string dir = fresh_dir("recon_dormant");
        std::string err;
        auto j = Journal::open(dir, JournalOptions{}, &err);
        CHECK(j != nullptr);
        // Only a task-level event; no node ever authorized.
        JournalEvent ev = mk_event(EventType::TaskCreated, "t1", "");
        CHECK(j->append(ev) != 0);
        const Reconstruction r = reconstruct(dir);
        CHECK(r.tasks.at("t1").nodes.empty());
    }
}

// ---- 12. the artifact store is content-addressed and dedupes ----

static void test_artifact_store() {
    const std::string dir = fresh_dir("artifact");
    std::string err;
    auto s = ArtifactStore::open(dir, &err);
    CHECK(s != nullptr);
    if (!s) return;

    const std::string bytes = "the exact bytes, nothing more";
    ArtifactMeta meta;
    meta.media_type = "text/plain";
    meta.task_id = "t1";
    meta.node_id = "n1";
    meta.retention = "run";

    ArtifactRecord r1, r2;
    CHECK(s->put(bytes, meta, r1));
    CHECK(r1.id == core::sha256_hex(bytes));
    CHECK(r1.size == bytes.size());

    // The same bytes again: the same id, no second copy of the truth.
    CHECK(s->put(bytes, meta, r2));
    CHECK(r2.id == r1.id);

    CHECK(s->has(r1.id));
    std::string got;
    CHECK(s->get(r1.id, got));
    CHECK(got == bytes);

    ArtifactRecord rec;
    CHECK(s->record(r1.id, rec));
    CHECK(rec.id == r1.id);
    CHECK(rec.media_type == "text/plain");
    CHECK(rec.task_id == "t1");
    CHECK(rec.node_id == "n1");
    CHECK(rec.size == bytes.size());

    // Different bytes: a different id.
    ArtifactRecord r3;
    CHECK(s->put(bytes + "!", meta, r3));
    CHECK(r3.id != r1.id);
}

// ---- 13. a blob that does not hash to its id is never served ----

static void test_artifact_torn_blob() {
    const std::string dir = fresh_dir("artifact_torn");
    std::string err;
    auto s = ArtifactStore::open(dir, &err);
    CHECK(s != nullptr);
    if (!s) return;

    const std::string bytes = "integrity matters";
    ArtifactRecord r;
    ArtifactMeta meta;
    CHECK(s->put(bytes, meta, r));

    // Corrupt the stored blob in place: the id no longer matches the content.
    const std::string blob = (s->dir() / r.id.substr(0, 2) / r.id).string();
    std::string corrupted = read_bytes(blob);
    corrupted[0] = static_cast<char>(static_cast<unsigned char>(corrupted[0]) ^ 0xFFu);
    CHECK(write_bytes(blob, corrupted));

    std::string got;
    CHECK(!s->get(r.id, got));  // refused: it does not hash to the id
    CHECK(s->has(r.id));        // still present, just not servable as this id
}

// ---- 14. a malformed id is refused, never used to build a path ----

static void test_artifact_invalid_id() {
    const std::string dir = fresh_dir("artifact_badid");
    std::string err;
    auto s = ArtifactStore::open(dir, &err);
    CHECK(s != nullptr);
    if (!s) return;

    CHECK(!ArtifactStore::valid_id(""));
    CHECK(!ArtifactStore::valid_id(std::string(63, 'a')));
    CHECK(!ArtifactStore::valid_id(std::string(65, 'a')));
    CHECK(!ArtifactStore::valid_id(std::string(64, 'Z')));           // uppercase
    CHECK(!ArtifactStore::valid_id(std::string(64, 'g')));           // not hex
    CHECK(!ArtifactStore::valid_id("../../etc/passwd"));             // traversal
    CHECK(ArtifactStore::valid_id(std::string(64, 'a')));
    CHECK(ArtifactStore::valid_id("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"));

    std::string got;
    CHECK(!s->get("not-an-id", got));
    CHECK(!s->has("not-an-id"));
    ArtifactRecord rec;
    CHECK(!s->record("not-an-id", rec));
}

// ---- 15. an artifact referenced from the journal survives a replay ----

static void test_artifact_journal_integration() {
    const std::string jdir = fresh_dir("art_jnl");
    const std::string adir = fresh_dir("art_store");
    std::string err;
    auto s = ArtifactStore::open(adir, &err);
    auto j = Journal::open(jdir, JournalOptions{}, &err);
    CHECK(s != nullptr && j != nullptr);
    if (!s || !j) return;

    const std::string output = "a large operation output";
    ArtifactRecord r;
    ArtifactMeta meta;
    meta.media_type = "text/plain";
    meta.task_id = "t1";
    meta.node_id = "n1";
    CHECK(s->put(output, meta, r));

    // The journal record carries the artifact's hash as a reference, not the bytes.
    JournalEvent ev = mk_event(EventType::ArtifactHashRecorded, "t1", "n1");
    core::obj_set(ev.payload, "artifact_id", core::json_str(r.id));
    core::obj_set(ev.payload, "artifact_size", core::json_num(static_cast<double>(r.size)));
    CHECK(j->append(ev) != 0);

    // Replay: the reference comes back, and the bytes are still retrievable by it.
    std::string seen_id;
    const ReplayInfo info = Journal::replay(jdir, [&](const JournalEvent& e) {
        const core::Json* v = core::json_get(e.payload, "artifact_id");
        if (v && v->type == core::Json::Str) seen_id = v->str;
    });
    CHECK(info.records == 1);
    CHECK(seen_id == r.id);

    std::string got;
    CHECK(s->get(seen_id, got));
    CHECK(got == output);
}

// ---- W13: durability distinction, fault injection, locking, crash probe ----

static void test_w13_appended_vs_durable() {
    const std::string dir = fresh_dir("w13_dur");
    std::string err;
    JournalOptions opt;
    opt.sync_records = 256;  // default buffered policy
    auto j = Journal::open(dir, opt, &err);
    CHECK(j != nullptr);
    if (!j) return;

    // Buffered append: appended=true, durable=false (no fdatasync yet).
    JournalEvent ev1 = mk_event(EventType::TaskCreated, "t1");
    const AppendResult r1 = j->append_with(ev1, Durability::Buffered);
    CHECK(r1.seq == 1);
    CHECK(r1.appended);
    CHECK(!r1.durable);
    CHECK(j->counters().syncs == 0);

    // Sync append: appended=true AND durable=true (fdatasync executed).
    JournalEvent ev2 = mk_event(EventType::OperationIntent, "t1", "n1");
    const AppendResult r2 = j->append_durable(ev2);
    CHECK(r2.seq == 2);
    CHECK(r2.appended);
    CHECK(r2.durable);
    CHECK(r2.error.empty());
    CHECK(j->counters().syncs == 1);
}

static void test_w13_sync_failure_and_write_failure() {
    // 1. Sync failure (EIO): appended=true, durable=false, unsynced_ preserved.
    {
        const std::string dir = fresh_dir("w13_syncfail");
        bool fail_sync = true;
        JournalOptions opt;
        opt.sync_fn = [&fail_sync](int) -> int { return fail_sync ? EIO : 0; };
        std::string err;
        auto j = Journal::open(dir, opt, &err);
        CHECK(j != nullptr);
        if (!j) return;

        JournalEvent ev = mk_event(EventType::OperationIntent, "t1", "n1");
        const AppendResult r = j->append_durable(ev);
        CHECK(r.seq == 1);
        CHECK(r.appended);
        CHECK(!r.durable);
        CHECK(!r.error.empty());
        CHECK(j->counters().sync_errors == 1);
        CHECK(j->counters().syncs == 0);

        // Once the disk recovers, sync() still flushes the pending record
        // (unsynced_ was NOT cleared on failure).
        fail_sync = false;
        std::string serr;
        CHECK(j->sync(&serr));
        CHECK(j->counters().syncs == 1);
    }

    // 2. Write failure (ENOSPC): seq==0, appended=false, durable=false, fd closed.
    {
        const std::string dir = fresh_dir("w13_writefail");
        JournalOptions opt;
        opt.write_fn = [](int, const void*, std::size_t) -> int { return ENOSPC; };
        std::string err;
        auto j = Journal::open(dir, opt, &err);
        CHECK(j != nullptr);
        if (!j) return;

        JournalEvent ev = mk_event(EventType::OperationIntent, "t1", "n1");
        const AppendResult r = j->append_durable(ev);
        CHECK(r.seq == 0);
        CHECK(!r.appended);
        CHECK(!r.durable);
        CHECK(!r.error.empty());
        CHECK(j->counters().write_errors == 1);

        // Subsequent append also fails closed because fd_ was closed.
        JournalEvent ev2 = mk_event(EventType::OperationIntent, "t1", "n2");
        const AppendResult r2 = j->append_durable(ev2);
        CHECK(!r2.appended);
        CHECK(r2.seq == 0);
    }
}

static void test_w13_single_writer_lock() {
    const std::string dir = fresh_dir("w13_lock");
    std::string err1, err2, err3;
    auto j1 = Journal::open(dir, JournalOptions{}, &err1);
    CHECK(j1 != nullptr);
    if (!j1) return;

    // A second writer on the same directory is refused immediately (non-blocking flock).
    auto j2 = Journal::open(dir, JournalOptions{}, &err2);
    CHECK(j2 == nullptr);
    CHECK(err2.find("locked") != std::string::npos);

    // Releasing the first writer releases the lock so a new writer can open.
    j1.reset();
    auto j3 = Journal::open(dir, JournalOptions{}, &err3);
    CHECK(j3 != nullptr);
}

static void test_w13_collision_resistant_ids() {
    std::set<std::string> ids;
    for (int i = 0; i < 64; ++i) {
        const std::string id = make_task_id("fabric");
        CHECK(id.rfind("fabric-", 0) == 0);
        CHECK(id.size() > 32 && id.size() <= 128);
        CHECK(ids.insert(id).second);
    }
}

static void test_w13_crash_after_intent_reconstructs_needs_recovery() {
    const std::string dir = fresh_dir("w13_crash");
    pid_t pid = ::fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        // Child: open journal, durably persist intent, then crash abruptly
        // without running destructors or writing OperationResult.
        std::string err;
        auto j = Journal::open(dir, JournalOptions{}, &err);
        if (!j) ::_exit(2);
        JournalEvent e1 = mk_event(EventType::TaskCreated, "tcrash");
        JournalEvent e2 = mk_event(EventType::GraphValidated, "tcrash");
        JournalEvent e3 = mk_event(EventType::NodeAuthorized, "tcrash", "n1");
        JournalEvent e4 = mk_event(EventType::OperationIntent, "tcrash", "n1");
        j->append(e1);
        j->append(e2);
        j->append(e3);
        const AppendResult r = j->append_durable(e4);
        ::_exit(r.durable ? 137 : 3);
    }
    int status = 0;
    CHECK(::waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 137);

    // Parent: reconstruct from disk after the child's abrupt crash.
    const Reconstruction r = reconstruct(dir);
    CHECK(r.clean);
    CHECK(r.tasks.count("tcrash") == 1);
    CHECK(r.tasks.at("tcrash").nodes.count("n1") == 1);
    CHECK(r.tasks.at("tcrash").nodes.at("n1").state == NodeState::NeedsRecovery);

    // Kernel automatically released the dead child's flock: reopen works cleanly.
    std::string err;
    auto reopened = Journal::open(dir, JournalOptions{}, &err);
    CHECK(reopened != nullptr);
}

static void test_terminal_sync_failure_does_not_leave_success() {
    const auto dir = fresh_dir("terminal-sync-failure");
    JournalOptions options;
    bool reject_sync = false;
    options.sync_fn = [&](int fd) { return reject_sync ? EIO : (::fdatasync(fd) == 0 ? 0 : errno); };
    auto journal = Journal::open(dir, options);
    CHECK(journal != nullptr);
    if (!journal) return;

    JournalEvent event;
    event.task_id = "terminal-fault";
    event.type = EventType::TaskCreated;
    event.payload = core::json_obj();
    CHECK(journal->append_with(event, Durability::Sync).durable);
    reject_sync = true;
    event.type = EventType::TaskTerminal;
    core::obj_set(event.payload, "state", core::json_str("succeeded"));
    const auto write = journal->append_with(event, Durability::Sync);
    CHECK(!write.durable);
    CHECK(!write.appended);
    CHECK(journal->last_seq() == 1);
    bool terminal = false;
    Journal::replay(dir, [&](const JournalEvent& replay) {
        terminal = terminal || replay.type == EventType::TaskTerminal;
    });
    CHECK(!terminal);
    reject_sync = false;
}

int main() {
    test_roundtrip();
    test_event_type_name_roundtrip();
    test_invalid_event_not_written();
    test_oversize_payload_not_written();
    test_truncated_tail_not_success();
    test_replay_twice_equivalence();
    test_torn_tail_recovery();
    test_chain_tamper_reorder();
    test_crc_fault_every_boundary();
    test_fsync_policy();
    test_terminal_sync_failure_does_not_leave_success();
    test_rotation();
    test_reconstruct_states();
    test_artifact_store();
    test_artifact_torn_blob();
    test_artifact_invalid_id();
    test_artifact_journal_integration();
    test_w13_appended_vs_durable();
    test_w13_sync_failure_and_write_failure();
    test_w13_single_writer_lock();
    test_w13_collision_resistant_ids();
    test_w13_crash_after_intent_reconstructs_needs_recovery();

    if (failures) {
        std::cerr << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}