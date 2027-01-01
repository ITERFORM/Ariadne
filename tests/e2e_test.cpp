#include "dd/agent/agent.hpp"
#include "dd/execution/coordinator.hpp"
#include "dd/laboratory/gate.hpp"
#include "dd/laboratory/hypothesis.hpp"
#include "dd/learn/service.hpp"
#include "dd/tools/fs_tools.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace dd;
using namespace dd::core;
using namespace dd::execution;
using namespace dd::laboratory;

static void check(bool passed, const char* message) {
    if (!passed) throw std::runtime_error(message);
}

static std::string get_string(const Json& json, const std::string& field) {
    const auto* value = json_get(json, field);
    return value && value->type == Json::Str ? value->str : std::string{};
}

struct ScriptedPlanner final : agent::LLMClient {
    fs::path workspace;
    std::string task_id;
    int round = 0;

    Message chat(const std::vector<Message>& messages, const Json&) override {
        Message response;
        response.role = "assistant";
        if (round > 0) {
            check(!messages.empty() && messages.back().role == "tool", "planner received a tool result");
            check(messages.back().tool_call_id == std::to_string(round - 1), "result correlates to call");
            const auto payload = json_parse_strict(messages.back().content);
            const auto expected = round == 1 ? "partial" : "succeeded";
            check(get_string(payload, "final_state") == expected, "verified round verdict");
            check(!get_string(payload, "terminal_seq").empty(), "terminal evidence reference");
            if (round == 1) task_id = get_string(payload, "task_id");
            else check(get_string(payload, "task_id") == task_id, "resume retains run identity");

            const auto record = reconstruct(get_string(payload, "journal_dir"));
            check(record.clean && record.tasks.size() == 1, "journal remains replayable");
            const auto& task = record.tasks.at(task_id);
            check(task_state_name(task.task_state) == std::string(expected), "replay matches live state");
            check(task.nodes.at("original").state == NodeState::Committed, "original committed");
            if (round == 1) check(task.nodes.at("probe").state == NodeState::Failed, "first verification node failed");
            else check(!task.nodes.count("probe") && task.nodes.at("proof").state == NodeState::Committed,
                       "failed verification node was replaced");
        }
        if (round == 2) {
            response.content = "verified";
            response.finish_reason = "stop";
            return response;
        }

        Json proposal = json_parse_strict(R"({
            "task":{"acceptance_criteria":["result:probe:ok"]},
            "nodes":[{"id":"original","tool":"write_file","arguments":{},
                      "acceptance_checks":["result:ok"]}]
        })");
        const auto make_args = [this](const std::string& name, const std::string& content) {
            Json args = json_obj();
            obj_set(args, "path", json_str((workspace / name).string()));
            obj_set(args, "content", json_str(content));
            return args;
        };
        Json nodes = *json_get(proposal, "nodes");
        obj_set(*nodes.arr[0], "arguments", make_args("original.txt", "original"));
        if (round == 1) {
            obj_set(proposal, "resume_task_id", json_str(task_id));
            Json marker = json_parse_strict(R"({
                "id":"marker","tool":"write_file","depends_on":["original"],
                "arguments":{}, "acceptance_checks":["result:ok"]
            })");
            obj_set(marker, "arguments", make_args("marker.txt", "confirmed"));
            arr_push(nodes, marker);
            obj_set(proposal, "task", json_parse_strict(R"({"acceptance_criteria":["result:proof:ok"]})"));
        }
        Json verification = json_parse_strict(R"({
            "id":"probe","tool":"read_file","depends_on":["original"],
            "verification":true,"arguments":{},"acceptance_checks":["result:ok"]
        })");
        Json args = json_obj();
        obj_set(args, "path", json_str((workspace / "marker.txt").string()));
        obj_set(verification, "arguments", args);
        if (round == 1) {
            obj_set(verification, "id", json_str("proof"));
            obj_set(verification, "replaces", json_str("probe"));
            obj_set(verification, "depends_on", json_parse_strict(R"(["marker"])"));
        }
        arr_push(nodes, verification);
        obj_set(proposal, "nodes", nodes);
        response.tool_calls = {{std::to_string(round), kProposalToolName, json_dump(proposal)}};
        ++round;
        return response;
    }
};

int main() {
    const auto base = fs::absolute(fs::path(std::getenv("DD_TEST_TMP") ? std::getenv("DD_TEST_TMP") :
                                            "build/tmp") / ("loop-" + std::to_string(::getpid())));
    const auto execution = base / "execution";
    const auto experiments = base / "lab";
    try {
        fs::create_directories(base);
        tools::ToolRegistry registry;
        register_proposal_tool(registry, true);
        std::map<std::string, int> writes;
        tools::ToolEntry writer;
        writer.name = "write_file";
        writer.schema = tools::write_file_schema();
        writer.handler = [&](const Json& args) {
            ++writes[get_string(args, "path")];
            return tools::fs_write(args);
        };
        registry.register_tool(writer);
        tools::ToolEntry reader;
        reader.name = "read_file";
        reader.schema = tools::read_file_schema();
        reader.handler = [](const Json& args) { return tools::fs_read(args); };
        registry.register_tool(reader);

        learn::ServiceOptions options;
        options.dir = base / "learn";
        options.skills_root = base / "skills";
        options.execution_journal_root = execution;
        options.lab_journal_root = experiments;
        options.govern = false;
        std::string error;
        auto learning = learn::LearnService::start(std::move(options), &error);
        check(learning != nullptr, "start learner");

        // Learn recurring patterns from two independent task runs of the same shape.
        for (int i = 0; i < 2; ++i) {
            ScriptedPlanner planner;
            planner.workspace = base / std::to_string(i);
            fs::create_directories(planner.workspace);
            agent::Agent agent;
            agent.registry = &registry;
            agent.llm = &planner;
            agent.fabric_enabled = true;
            agent.fabric_workspace = planner.workspace.string();
            agent.fabric_journal_dir = execution.string();
            agent.fabric_grants = {{"files.write", agent.fabric_workspace, "operator", 0, 2}};
            agent.fabric_outcomes = learning->sink();
            struct Gate final : agent::ToolGate {
                int verification_calls = 0;
                std::optional<std::string> veto(const ToolCall& call) override {
                    if (call.name == "read_file") ++verification_calls;
                    return std::nullopt;
                }
            } gate;
            agent.gate = &gate;
            check(agent.run("Create and verify the requested files.") == "verified", "complete scripted turn");
            check(writes.at((planner.workspace / "original.txt").string()) == 1, "committed write ran once");
            check(writes.at((planner.workspace / "marker.txt").string()) == 1, "new work ran once");
            check(gate.verification_calls == 2, "verification operations pass through the tool gate");
        }
        check(learning->wait_idle(std::chrono::seconds(5)), "drain learning");
        check(learning->status().outcomes == 4, "learn only real terminal evidence");
        check(learning->status().drafts == 2, "draft both a strategy and a failure cause");
        for (const auto& entry : fs::recursive_directory_iterator(base / "skills")) {
            if (entry.path().filename() != "SKILL.md") continue;
            std::ifstream skill(entry.path());
            const std::string content((std::istreambuf_iterator<char>(skill)), {});
            check(content.find("state: probation") != std::string::npos, "candidate starts in probation");
            check(content.find("## Regression tests") != std::string::npos, "includes regression tests");
        }

        std::vector<Hypothesis> hypotheses;
        check(derive_hypotheses(execution, hypotheses, &error) && !hypotheses.empty(), "derive from real checks");
        for (const auto& hypothesis : hypotheses) {
            ExperimentHistory history;
            check(fold_experiment(experiments, hypothesis.exp_id, history, &error), "replay lab journal");
            check(history.source_task == hypothesis.bottleneck.task_id &&
                  history.source_seq == std::to_string(hypothesis.bottleneck.seq), "evidence published");
            auto journal = open_experiment_journal(experiments, hypothesis.exp_id, &error);
            check(journal != nullptr, "open proposed experiment");
            Corpus corpus;
            corpus.benchmarks.emplace_back();
            corpus.benchmarks.back().name = "probe";
            check(!approval_gate(*journal, hypothesis.exp_id, corpus, &error).promote_ok,
                  "unapproved experiment held");
        }
        learning->stop();
        fs::remove_all(base);
    } catch (const std::exception& e) {
        fs::remove_all(base);
        std::cerr << "autonomous loop: " << e.what() << '\n';
        return 1;
    }
    std::cout << "autonomous loop: all checks passed\n";
}
