#include "dd/learn/codec.hpp"
#include "dd/learn/service.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace dd::learn;

int main() {
    OutcomeRec outcome;
    outcome.uri.id = "strategy-test";
    outcome.outcome = Outcome::Helped;
    outcome.trigger = "task_verified";
    outcome.terms = {"file_exists", "write_file"};
    outcome.verification = VerificationRef{"42", "digest", "proposal-demo"};
    const auto decoded = canonical(Record{outcome});
    const auto& restored = std::get<OutcomeRec>(decoded);
    if (!restored.verification || restored.verification->journal_seq != "42" ||
        restored.verification->graph_digest != "digest" ||
        restored.verification->task_id != "proposal-demo") return 1;
    Stats stats;
    stats.apply(decoded);
    stats.apply(decoded);
    Stats snapshot;
    if (decode_stats(kStatsVersion, encode_stats(stats), snapshot) != Decode::Ok ||
        snapshot.verified_patterns.at("strategy-test").task_ids.size() != 1) return 1;

    const char* temp = std::getenv("DD_TEST_TMP");
    const auto root = fs::absolute(fs::path(temp ? temp : "build/tmp") /
                                   ("verify-learn-" + std::to_string(::getpid())));
    ServiceOptions options;
    options.dir = root / "learn";
    options.skills_root = root / "skills";
    options.execution_journal_root = root / "execution";
    options.govern = false;
    auto service = LearnService::start(options);
    if (!service) return 1;

    dd::know::Event missing;
    missing.type = dd::know::Event::Type::TaskVerifiedSuccess;
    service->sink()->emit(std::move(missing));
    dd::know::Event forged;
    forged.type = dd::know::Event::Type::TaskVerifiedSuccess;
    forged.task.emplace();
    forged.task->task_id = "proposal-abcdef-1";
    forged.task->journal_dir = (options.execution_journal_root / forged.task->task_id).string();
    forged.task->journal_seq = "42";
    forged.task->graph_digest = "digest";
    service->sink()->emit(std::move(forged));
    const bool drained = service->wait_idle(std::chrono::seconds(5));
    const auto status = service->status();
    service->stop();
    fs::remove_all(root);
    if (!drained || status.rejected != 2 || status.outcomes != 0 || status.drafts != 0) return 1;
    std::cout << "verified learning: references replay and unverified outcomes are rejected\n";
}
