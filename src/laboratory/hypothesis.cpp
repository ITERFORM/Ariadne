#include "dd/laboratory/hypothesis.hpp"

#include <algorithm>
#include <map>

#include "dd/core/sha256.hpp"
#include "dd/laboratory/records.hpp"

namespace dd::laboratory {
namespace {

using execution::EventType;
using execution::Journal;
using execution::JournalEvent;
namespace fs = std::filesystem;

std::string text(const JournalEvent& event, const char* key) {
    const auto* value = core::json_get(event.payload, key);
    return value && value->type == core::Json::Str ? value->str : std::string{};
}

bool fold_task(const fs::path& dir, std::vector<Hypothesis>& out, std::string* err) {
    std::map<std::string, Bottleneck> bottlenecks;
    std::vector<JournalEvent> round;
    std::map<std::string, std::vector<JournalEvent>> timings;
    const auto replay = Journal::replay(dir, [&](const JournalEvent& event) {
        if (event.task_id != dir.filename()) return;
        if (event.type == EventType::TaskCreated) round.clear();
        if (event.type == EventType::CheckFailed || event.type == EventType::NodeFailed ||
            event.type == EventType::OperationResult)
            round.push_back(event);
        if (event.type != EventType::TaskTerminal) return;
        const auto state = text(event, "state");
        if (state != "failed" && state != "partial" && state != "succeeded") return;
        for (const auto& observed : round) {
            if (observed.type == EventType::OperationResult) {
                const auto* ok = core::json_get(observed.payload, "ok");
                const auto* duration = core::json_get(observed.payload, "duration_ns");
                if (ok && ok->b && duration && duration->num > 0) timings[observed.node_id].push_back(observed);
                continue;
            }
            std::string reason = text(observed, "criterion");
            if (reason.empty()) reason = text(observed, "reason");
            if (reason.empty()) reason = text(observed, "error");
            if (reason.empty()) reason = execution::event_type_name(observed.type);
            const auto signature = std::string(execution::event_type_name(observed.type)) +
                                   "\n" + observed.node_id + "\n" + reason;
            auto [it, inserted] = bottlenecks.try_emplace(signature, Bottleneck{
                observed.task_id, observed.node_id, observed.seq, observed.type, reason, 1});
            if (!inserted) {
                ++it->second.occurrence_count;
                it->second.seq = observed.seq;
            }
        }
        round.clear();
    });
    if (replay.bad_segments || replay.chain_broken || replay.undecodable || replay.newer) {
        if (err) *err = "cannot derive hypotheses from damaged journal " + dir.string();
        return false;
    }

    for (const auto& [signature, bottleneck] : bottlenecks) {
        Hypothesis h;
        h.exp_id = "exp-journal-" + core::sha256_hex(bottleneck.task_id + "\n" + signature).substr(0, 24);
        h.bottleneck = bottleneck;
        if (bottleneck.type == EventType::CheckFailed) {
            h.claim = "A candidate can satisfy the recorded check under the same regression corpus.";
            h.metric = "Reduce failures of the cited check from the observed " +
                       std::to_string(bottleneck.occurrence_count) + " to zero.";
        } else {
            h.claim = "A candidate can complete the cited operation on the input that failed.";
            h.metric = "Zero failed invocations of the cited operation on the regression corpus.";
        }
        out.push_back(std::move(h));
    }
    for (const auto& [node, samples] : timings) {
        if (samples.size() < 2) continue;
        const auto duration = [](const JournalEvent& event) {
            return core::json_get(event.payload, "duration_ns")->num;
        };
        const auto [fastest, slowest] = std::minmax_element(samples.begin(), samples.end(),
            [&](const JournalEvent& a, const JournalEvent& b) { return duration(a) < duration(b); });
        if (duration(*slowest) <= duration(*fastest) * 2) continue;
        Hypothesis h;
        h.exp_id = "exp-journal-" + core::sha256_hex(slowest->task_id + "\nlatency\n" + node).substr(0, 24);
        h.bottleneck = {slowest->task_id, node, slowest->seq, EventType::OperationResult,
                        "observed wall-clock variation", static_cast<int>(samples.size())};
        h.claim = "A candidate can bring the slow input closer to the same operation's fastest observed run.";
        h.metric = "Reduce the cited operation's slow-case duration from " +
            std::to_string(duration(*slowest) / 1e6) + " ms to " +
            std::to_string(duration(*fastest) / 1e6) + " ms or less.";
        out.push_back(std::move(h));
    }
    return true;
}

}  // namespace

bool derive_hypotheses(const fs::path& root, std::vector<Hypothesis>& out, std::string* err) {
    out.clear();
    if (err) err->clear();
    std::error_code ec;
    fs::directory_iterator entries(root, ec);
    if (ec == std::errc::no_such_file_or_directory) return true;
    if (ec) {
        if (err) *err = ec.message();
        return false;
    }
    std::vector<fs::path> tasks;
    for (auto it = entries; it != fs::directory_iterator{}; it.increment(ec)) {
        if (ec) break;
        if (fs::is_directory(it->symlink_status(ec))) tasks.push_back(it->path());
        if (ec) break;
    }
    if (ec) {
        if (err) *err = ec.message();
        return false;
    }
    std::sort(tasks.begin(), tasks.end());
    for (const auto& task : tasks)
        if (!fold_task(task, out, err)) return false;
    return true;
}

bool derive_hypotheses_for_task(const fs::path& root, const std::string& task_id,
                                std::vector<Hypothesis>& out, std::string* err) {
    out.clear();
    if (err) err->clear();
    const fs::path component(task_id);
    if (component.empty() || component.filename() != component || component == "." || component == "..") {
        if (err) *err = "invalid task id";
        return false;
    }
    std::error_code ec;
    const auto status = fs::symlink_status(root / component, ec);
    if (ec == std::errc::no_such_file_or_directory) return true;
    if (ec || !fs::is_directory(status)) {
        if (err) *err = "execution journal is not a task directory";
        return false;
    }
    return fold_task(root / component, out, err);
}

bool publish_hypotheses(const fs::path& execution_root, const fs::path& laboratory_root,
                        const std::string& task_id, std::string* err) {
    std::vector<Hypothesis> hypotheses;
    const bool read = task_id.empty() ? derive_hypotheses(execution_root, hypotheses, err)
                                     : derive_hypotheses_for_task(execution_root, task_id, hypotheses, err);
    if (!read) return false;
    for (const auto& h : hypotheses) {
        auto journal = open_experiment_journal(laboratory_root, h.exp_id, err);
        if (!journal) return false;
        ExperimentHistory history;
        if (!fold_experiment(laboratory_root, h.exp_id, history, err)) return false;
        if (history.experiments_seen) continue;
        ExperimentProposedRecord proposal;
        proposal.hypothesis = h.claim;
        proposal.metric = h.metric;
        proposal.source_task = h.bottleneck.task_id;
        proposal.source_seq = h.bottleneck.seq;
        if (!record_experiment_proposed(*journal, h.exp_id, proposal, err)) return false;
    }
    return true;
}

}  // namespace dd::laboratory
