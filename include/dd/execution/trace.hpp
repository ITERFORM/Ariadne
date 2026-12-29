#pragma once
// W10 — causal observability: the read side of the journal. §10 requires every
// significant event to be joinable by a stable identifier, and the trace to
// answer — without relying on conversational memory — "why did Ariadne run
// this command, what authorized it, what did it touch, what proved the result,
// and what would happen if the same process were restarted now?". The journal
// (W5) is the durable half; this module is the join: it replays a journal
// directory, folds the records of one task into per-operation chains keyed by
// node and operation id, and renders them as a report.
//
// The replay report is the deterministic verifier report: the same corpus
// replays to byte-identical reports, twice, in-process. It contains no wall
// clock, no host name, no load average — only what the journal bytes say —
// so a maintainer can diff two runs' reports and see exactly what changed.
// The optional baseline comparison (§11: observed usage vs recorded baseline)
// is the one part that reads outside the journal, and it is reported as a
// ratio and a verdict, never as a decision.
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "dd/core/json.hpp"

namespace dd {
namespace execution {

// One operation's joined chain, as the journal records it. Fields stay empty
// when the journal has no record for them — the report never invents.
struct TraceOperation {
    std::string node_id;
    std::string operation_id;
    std::string tool;
    std::string effect;        // contract classes (§10), as journaled
    std::string retry;
    std::string parallel;
    std::string workspace;
    std::string source_revision;
    std::uint64_t registry_generation = 0;
    std::vector<std::string> scope_paths;  // what it touched
    std::string program;
    std::string endpoint;
    bool authorized = false;
    std::string authorization;  // "granted" | "refused: <reason>" | ""
    bool has_result = false;
    bool ok = false;
    std::uint64_t duration_ns = 0;   // monotonic wall, as journaled
    std::uint64_t result_bytes = 0;
    std::string artifact_id;         // content-addressed large output
    std::string verification_id;
    bool verified = false;
    std::string terminal;            // "committed" | "failed" | "cancelled" | ""
    std::string error;
    std::uint64_t first_seq = 0;
    std::uint64_t last_seq = 0;
};

struct TraceReport {
    std::string task_id;
    std::string graph_revision;
    std::uint64_t records = 0;       // records of this task in the journal
    std::vector<TraceOperation> operations;  // ordered by first seq
    core::Json task_summary;         // the TaskTerminal payload; Null when none
    bool found = false;              // false when the task has no records

    // Byte-stable serialization: fixed key order, insertion-ordered objects.
    // Two calls on the same report produce identical bytes.
    core::Json to_json() const;
    // The §10 question answered per operation, as plain text.
    std::string narrative() const;
};

// Replays journal_dir and joins every record of task_id into per-operation
// chains. task_id must be non-empty; the report is empty when the task has no
// records. Replaying is read-only and idempotent (W5 contract).
TraceReport correlate(const std::filesystem::path& journal_dir, const std::string& task_id);

struct ReplayReport {
    core::Json report;    // the deterministic document (schema ariadne-replay-report/1)
    bool deterministic = false;  // two in-process replays produced identical streams
    std::uint64_t records = 0;
};

// The deterministic verifier report: replays dir twice, requires identical
// canonical record streams, folds the reconstruction, and aggregates
// per-operation telemetry. When baseline_path names a readable baseline file,
// the report carries the §11 comparison. Never throws on a damaged journal:
// damage is reported through replay_info and a !clean reconstruction.
ReplayReport replay_report(const std::filesystem::path& journal_dir,
                           const std::string& baseline_path = "");

}  // namespace execution
}  // namespace dd