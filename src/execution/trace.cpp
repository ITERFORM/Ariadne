// src/execution/trace.cpp — W10 causal observability. See trace.hpp for the
// contract. The join is a pure function of the journal bytes: no clock, no
// host state, no conversational memory enters the report.
#include "dd/execution/trace.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <sstream>

#include "dd/execution/journal.hpp"
#include "dd/execution/telemetry.hpp"

namespace dd::execution {
namespace {

std::string jstr(const core::Json& o, const char* k) {
    const core::Json* v = core::json_get(o, k);
    return (v && v->type == core::Json::Str) ? v->str : std::string();
}

double jnum(const core::Json& o, const char* k) {
    const core::Json* v = core::json_get(o, k);
    return (v && v->type == core::Json::Num) ? v->num : 0.0;
}

std::vector<std::string> jstrs(const core::Json& o, const char* k) {
    std::vector<std::string> out;
    const core::Json* v = core::json_get(o, k);
    if (v && v->type == core::Json::Arr) {
        for (const auto& e : v->arr) {
            if (e && e->type == core::Json::Str) out.push_back(e->str);
        }
    }
    return out;
}

core::Json json_strs(const std::vector<std::string>& v) {
    core::Json a = core::json_arr();
    for (const auto& s : v) core::arr_push(a, core::json_str(s));
    return a;
}

// Nearest-rank percentile of a sorted sample. Empty sample -> 0.
double percentile(const std::vector<double>& sorted, double p) {
    if (sorted.empty()) return 0.0;
    const double rank = std::ceil(p / 100.0 * static_cast<double>(sorted.size()));
    const std::size_t idx = static_cast<std::size_t>(std::max<double>(1.0, rank)) - 1;
    return sorted[std::min(idx, sorted.size() - 1)];
}

}  // namespace

TraceReport correlate(const std::filesystem::path& journal_dir, const std::string& task_id) {
    TraceReport rep;
    rep.task_id = task_id;
    if (task_id.empty()) return rep;

    std::map<std::string, TraceOperation> ops;  // node id -> joined chain
    Journal::replay(journal_dir, [&](const JournalEvent& ev) {
        if (ev.task_id != task_id) return;
        rep.found = true;
        ++rep.records;
        if (rep.graph_revision.empty()) rep.graph_revision = ev.graph_revision;

        auto& op = ops[ev.node_id];
        if (op.node_id.empty()) op.node_id = ev.node_id;
        if (op.first_seq == 0) op.first_seq = ev.seq;
        op.last_seq = ev.seq;

        switch (ev.type) {
            case EventType::NodeAuthorized:
                op.authorized = true;
                op.authorization = "granted";
                break;
            case EventType::AuthorizationRefused:
                op.authorization = "refused: " + jstr(ev.payload, "reason");
                break;
            case EventType::OperationIntent:
                op.operation_id = jstr(ev.payload, "operation_id");
                op.tool = jstr(ev.payload, "tool");
                op.effect = jstr(ev.payload, "effect");
                op.retry = jstr(ev.payload, "retry");
                op.parallel = jstr(ev.payload, "parallel");
                op.scope_paths = jstrs(ev.payload, "scope_paths");
                op.program = jstr(ev.payload, "program");
                op.endpoint = jstr(ev.payload, "endpoint");
                op.workspace = jstr(ev.payload, "workspace");
                op.source_revision = jstr(ev.payload, "source_revision");
                op.registry_generation =
                    static_cast<std::uint64_t>(jnum(ev.payload, "registry_generation"));
                break;
            case EventType::OperationResult: {
                op.has_result = true;
                const core::Json* okv = core::json_get(ev.payload, "ok");
                op.ok = okv && okv->type == core::Json::Bool && okv->b;
                op.duration_ns = static_cast<std::uint64_t>(jnum(ev.payload, "duration_ns"));
                op.result_bytes = static_cast<std::uint64_t>(jnum(ev.payload, "result_bytes"));
                op.error = jstr(ev.payload, "error");
                break;
            }
            case EventType::ArtifactHashRecorded:
                op.artifact_id = jstr(ev.payload, "artifact_id");
                break;
            case EventType::VerificationStarted:
                op.verification_id = jstr(ev.payload, "verification_id");
                break;
            case EventType::CheckPassed:
                op.verified = true;
                break;
            case EventType::CheckFailed:
                op.verified = false;
                if (op.error.empty()) op.error = jstr(ev.payload, "reason");
                break;
            case EventType::NodeCommitted:
                op.terminal = "committed";
                if (op.operation_id.empty()) op.operation_id = jstr(ev.payload, "operation_id");
                if (op.verification_id.empty())
                    op.verification_id = jstr(ev.payload, "verification_id");
                break;
            case EventType::NodeFailed:
                op.terminal = "failed";
                if (op.error.empty()) op.error = jstr(ev.payload, "error");
                break;
            case EventType::NodeCancelled:
                op.terminal = "cancelled";
                break;
            case EventType::TaskTerminal:
                rep.task_summary = ev.payload;
                break;
            default:
                break;
        }
    });

    for (auto& [nid, op] : ops) {
        if (nid.empty()) continue;  // task-level events carry no node
        rep.operations.push_back(op);
    }
    std::sort(rep.operations.begin(), rep.operations.end(),
              [](const TraceOperation& a, const TraceOperation& b) {
                  return a.first_seq < b.first_seq;
              });
    return rep;
}

core::Json TraceReport::to_json() const {
    core::Json o = core::json_obj();
    core::obj_set(o, "schema", core::json_str("ariadne-trace/1"));
    core::obj_set(o, "task_id", core::json_str(task_id));
    core::obj_set(o, "graph_revision", core::json_str(graph_revision));
    core::obj_set(o, "found", core::json_bool(found));
    core::obj_set(o, "records", core::json_num(static_cast<double>(records)));
    core::Json ops = core::json_arr();
    for (const auto& op : operations) {
        core::Json e = core::json_obj();
        core::obj_set(e, "node_id", core::json_str(op.node_id));
        core::obj_set(e, "operation_id", core::json_str(op.operation_id));
        core::obj_set(e, "tool", core::json_str(op.tool));
        core::obj_set(e, "effect", core::json_str(op.effect));
        core::obj_set(e, "retry", core::json_str(op.retry));
        core::obj_set(e, "parallel", core::json_str(op.parallel));
        core::obj_set(e, "scope_paths", json_strs(op.scope_paths));
        core::obj_set(e, "program", core::json_str(op.program));
        core::obj_set(e, "endpoint", core::json_str(op.endpoint));
        core::obj_set(e, "workspace", core::json_str(op.workspace));
        core::obj_set(e, "source_revision", core::json_str(op.source_revision));
        core::obj_set(e, "registry_generation",
                      core::json_num(static_cast<double>(op.registry_generation)));
        core::obj_set(e, "authorized", core::json_bool(op.authorized));
        core::obj_set(e, "authorization", core::json_str(op.authorization));
        core::obj_set(e, "has_result", core::json_bool(op.has_result));
        core::obj_set(e, "ok", core::json_bool(op.ok));
        core::obj_set(e, "duration_ns", core::json_num(static_cast<double>(op.duration_ns)));
        core::obj_set(e, "result_bytes", core::json_num(static_cast<double>(op.result_bytes)));
        core::obj_set(e, "artifact_id", core::json_str(op.artifact_id));
        core::obj_set(e, "verification_id", core::json_str(op.verification_id));
        core::obj_set(e, "verified", core::json_bool(op.verified));
        core::obj_set(e, "terminal", core::json_str(op.terminal));
        core::obj_set(e, "error", core::json_str(op.error));
        core::obj_set(e, "first_seq", core::json_num(static_cast<double>(op.first_seq)));
        core::obj_set(e, "last_seq", core::json_num(static_cast<double>(op.last_seq)));
        core::arr_push(ops, e);
    }
    core::obj_set(o, "operations", ops);
    core::obj_set(o, "task_summary", task_summary);
    return o;
}

std::string TraceReport::narrative() const {
    std::ostringstream os;
    os << "task " << task_id;
    if (!found) os << " (no records in journal)";
    if (!graph_revision.empty()) os << " revision " << graph_revision;
    os << "; " << records << " record(s), " << operations.size() << " operation(s)\n";
    for (const auto& op : operations) {
        os << "  [" << op.node_id << "] op "
           << (op.operation_id.empty() ? "?" : op.operation_id) << ": tool="
           << (op.tool.empty() ? "?" : op.tool) << " classes="
           << (op.effect.empty() ? "?" : op.effect) << "/" << (op.retry.empty() ? "?" : op.retry)
           << "/" << (op.parallel.empty() ? "?" : op.parallel);
        os << "; authorized=" << (op.authorization.empty() ? "no record" : op.authorization);
        if (!op.scope_paths.empty()) {
            os << "; touched=";
            for (std::size_t i = 0; i < op.scope_paths.size(); ++i) {
                if (i) os << ",";
                os << op.scope_paths[i];
            }
        }
        if (!op.program.empty()) os << "; program=" << op.program;
        if (!op.endpoint.empty()) os << "; endpoint=" << op.endpoint;
        if (!op.workspace.empty()) os << "; workspace=" << op.workspace;
        os << "; duration=" << op.duration_ns << "ns";
        if (op.has_result) {
            os << "; result=" << (op.ok ? "ok" : "error") << " " << op.result_bytes << "B";
        }
        if (!op.artifact_id.empty()) os << "; artifact=" << op.artifact_id;
        if (!op.verification_id.empty()) {
            os << "; verification=" << op.verification_id
               << (op.verified ? " passed" : " (no CheckPassed record)");
        }
        os << "; terminal=" << (op.terminal.empty() ? "none" : op.terminal);
        if (!op.error.empty()) os << "; error=" << op.error;
        os << "\n";
    }
    return os.str();
}

ReplayReport replay_report(const std::filesystem::path& journal_dir,
                           const std::string& baseline_path) {
    // Two in-process replays; the canonical record streams must be identical.
    std::vector<std::string> dumps1, dumps2;
    std::vector<double> durations;
    double total_bytes = 0.0;
    std::uint64_t op_count = 0;

    const ReplayInfo info1 = Journal::replay(journal_dir, [&](const JournalEvent& ev) {
        dumps1.push_back(canonical_event_json(ev, true));
        if (ev.type == EventType::OperationResult) {
            ++op_count;
            durations.push_back(jnum(ev.payload, "duration_ns"));
            total_bytes += jnum(ev.payload, "result_bytes");
        }
    });
    const ReplayInfo info2 = Journal::replay(journal_dir, [&](const JournalEvent& ev) {
        dumps2.push_back(canonical_event_json(ev, true));
    });

    const bool deterministic =
        dumps1 == dumps2 && info1.records == info2.records &&
        info1.last_seq == info2.last_seq && info1.chain_broken == info2.chain_broken &&
        info1.undecodable == info2.undecodable && info1.newer == info2.newer &&
        info1.bad_segments == info2.bad_segments && info1.torn_bytes == info2.torn_bytes;

    // The fold is a pure function of the record sequence (W5 exit gate).
    const Reconstruction rec = reconstruct(journal_dir);

    std::sort(durations.begin(), durations.end());
    double sum = 0.0;
    for (double d : durations) sum += d;
    const double mean_bytes = op_count > 0 ? total_bytes / static_cast<double>(op_count) : 0.0;
    const double p95_wall_ms = percentile(durations, 95.0) / 1e6;

    core::Json report = core::json_obj();
    core::obj_set(report, "schema", core::json_str("ariadne-replay-report/1"));
    core::obj_set(report, "journal_dir", core::json_str(journal_dir.string()));

    core::Json det = core::json_obj();
    core::obj_set(det, "replays", core::json_num(2.0));
    core::obj_set(det, "identical", core::json_bool(deterministic));
    core::obj_set(det, "records", core::json_num(static_cast<double>(info1.records)));
    core::obj_set(report, "determinism", det);

    core::Json ri = core::json_obj();
    core::obj_set(ri, "records", core::json_num(static_cast<double>(info1.records)));
    core::obj_set(ri, "newer", core::json_num(static_cast<double>(info1.newer)));
    core::obj_set(ri, "undecodable", core::json_num(static_cast<double>(info1.undecodable)));
    core::obj_set(ri, "chain_broken", core::json_num(static_cast<double>(info1.chain_broken)));
    core::obj_set(ri, "bad_segments", core::json_num(static_cast<double>(info1.bad_segments)));
    core::obj_set(ri, "torn_bytes", core::json_num(static_cast<double>(info1.torn_bytes)));
    core::obj_set(ri, "last_seq", core::json_num(static_cast<double>(info1.last_seq)));
    core::obj_set(report, "replay_info", ri);

    core::Json rj = core::json_obj();
    core::obj_set(rj, "clean", core::json_bool(rec.clean));
    core::Json tasks = core::json_obj();
    for (const auto& [tid, trec] : rec.tasks) {
        core::Json t = core::json_obj();
        core::obj_set(t, "task_state", core::json_str(task_state_name(trec.task_state)));
        core::obj_set(t, "revision", core::json_str(trec.revision));
        core::obj_set(t, "last_seq", core::json_num(static_cast<double>(trec.last_seq)));
        core::Json nodes = core::json_obj();
        for (const auto& [nid, nrec] : trec.nodes) {
            core::Json ne = core::json_obj();
            core::obj_set(ne, "state", core::json_str(node_state_name(nrec.state)));
            core::obj_set(ne, "last_seq", core::json_num(static_cast<double>(nrec.last_seq)));
            core::obj_set(nodes, nid, ne);
        }
        core::obj_set(t, "nodes", nodes);
        core::obj_set(tasks, tid, t);
    }
    core::obj_set(rj, "tasks", tasks);
    core::obj_set(report, "reconstruction", rj);

    core::Json tel = core::json_obj();
    core::obj_set(tel, "operations", core::json_num(static_cast<double>(op_count)));
    core::Json dur = core::json_obj();
    core::obj_set(dur, "p50_ns", core::json_num(percentile(durations, 50.0)));
    core::obj_set(dur, "p95_ns", core::json_num(percentile(durations, 95.0)));
    core::obj_set(dur, "total_ns", core::json_num(sum));
    core::obj_set(tel, "duration_ns", dur);
    core::obj_set(tel, "result_bytes_total", core::json_num(total_bytes));
    core::obj_set(tel, "result_bytes_mean", core::json_num(mean_bytes));
    core::obj_set(report, "telemetry", tel);

    if (!baseline_path.empty()) {
        ResourceBaseline b;
        core::Json baseline_section = core::json_obj();
        core::obj_set(baseline_section, "path", core::json_str(baseline_path));
        if (load_resource_baseline(baseline_path, b)) {
            // The journal carries wall duration, not CPU time; mean_cpu_ms
            // stays 0 and the cpu ratio is reported as 0 (no data).
            const BaselineComparison cmp =
                compare_baseline(b, p95_wall_ms, 0.0, mean_bytes);
            core::obj_set(baseline_section, "present", core::json_bool(true));
            core::obj_set(baseline_section, "verdict", core::json_str(cmp.verdict));
            core::obj_set(baseline_section, "wall_ratio", core::json_num(cmp.wall_ratio));
            core::obj_set(baseline_section, "cpu_ratio", core::json_num(cmp.cpu_ratio));
            core::obj_set(baseline_section, "bytes_ratio", core::json_num(cmp.bytes_ratio));
            core::Json base = core::json_obj();
            core::obj_set(base, "samples",
                          core::json_num(static_cast<double>(b.samples)));
            core::obj_set(base, "p50_wall_ms", core::json_num(b.p50_wall_ms));
            core::obj_set(base, "p95_wall_ms", core::json_num(b.p95_wall_ms));
            core::obj_set(base, "mean_cpu_ms", core::json_num(b.mean_cpu_ms));
            core::obj_set(base, "mean_result_bytes", core::json_num(b.mean_result_bytes));
            core::obj_set(baseline_section, "baseline", base);
        } else {
            core::obj_set(baseline_section, "present", core::json_bool(false));
            core::obj_set(baseline_section, "error", core::json_str("unreadable baseline"));
        }
        core::obj_set(report, "baseline", baseline_section);
    }

    ReplayReport rr;
    rr.report = report;
    rr.deterministic = deterministic;
    rr.records = info1.records;
    return rr;
}

}  // namespace dd::execution