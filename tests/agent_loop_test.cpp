// tests/agent_loop_test.cpp — agent run loop + helpers against a scripted LLM.
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <vector>
#include <memory>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include "dd/agent/agent.hpp"
#include "dd/agent/iteration_budget.hpp"
#include "dd/core/message.hpp"
#include "dd/core/json.hpp"
#include "dd/tools/registry.hpp"
#include "dd/tools/tool.hpp"
#include "dd/execution/coordinator.hpp"

using namespace dd;
using dd::core::Json;

#define CHECK(c)                                                             \
    do {                                                                     \
        if (!(c)) {                                                          \
            std::cerr << "FAIL: " << __func__ << " line " << __LINE__ << "\n"; \
            return 1;                                                        \
        }                                                                    \
    } while (0)

struct Mock : agent::LLMClient {
    int calls = 0;
    core::Message chat(const std::vector<core::Message>& msgs, const core::Json& tools) override {
        (void)msgs;
        ++calls;
        if (tools.type == Json::Arr && tools.arr.empty()) {
            core::Message m;
            m.role = "assistant";
            m.content = "final summary";
            m.finish_reason = "stop";
            return m;
        }
        if (calls == 1) {
            core::Message m;
            m.role = "assistant";
            m.tool_calls = {
                {"c1", "echo", "{\"x\":1}"},
                {"c2", "echo", "{\"x\":1}"},
                {"c3", "read_file", "{\"path\":\"/a/b\"}"},
            };
            return m;
        }
        core::Message m;
        m.role = "assistant";
        m.content = "done";
        m.finish_reason = "stop";
        return m;
    }
};

static int test_helpers() {
    std::vector<core::ToolCall> calls = {
        {"c1", "echo", "{\"x\":1}"},
        {"c2", "echo", "{\"x\":1}"},
        {"c3", "read_file", "{\"path\":\"/a\"}"},
    };
    auto d = agent::dedup_tool_calls(calls);
    CHECK(d.size() == 2);
    CHECK(d[0].id == "c1" && d[1].id == "c3");

    std::vector<core::ToolCall> dels;
    for (int i = 0; i < 5; ++i) dels.push_back({"d" + std::to_string(i), "delegate_task", "{}"});
    dels.push_back({"e", "echo", "{}"});
    auto capped = agent::cap_delegate_calls(dels, 3);
    CHECK(capped.size() == 4);
    int kept = 0;
    for (auto& t : capped) if (t.name == "delegate_task") ++kept;
    CHECK(kept == 3);

    CHECK(agent::get_budget_warning(9, 10, 0.9, 0.75).find("BUDGET WARNING") != std::string::npos);
    CHECK(agent::get_budget_warning(8, 10, 0.9, 0.75).find("BUDGET:") != std::string::npos);
    CHECK(agent::get_budget_warning(8, 10, 0.9, 0.75).find("WARNING") == std::string::npos);
    CHECK(agent::get_budget_warning(2, 10, 0.9, 0.75).empty());

    // Parallelism is decided from the registered contract, so the batch is
    // tested against a registry that carries one.
    tools::ToolRegistry preg;
    tools::ToolEntry rf;
    rf.name = "read_file";
    rf.handler = [](const Json&) { return std::string("x"); };
    preg.register_tool(rf);
    tools::ToolEntry sh;
    sh.name = "run_terminal";
    sh.handler = [](const Json&) { return std::string("x"); };
    preg.register_tool(sh);
    tools::ToolEntry mcp;
    mcp.name = "srv_read";
    mcp.toolset = "srv";
    mcp.handler = [](const Json&) { return std::string("x"); };
    preg.register_tool(mcp);

    std::vector<core::ToolCall> p1 = {
        {"a", "read_file", "{\"path\":\"/x/f1\"}"},
        {"b", "read_file", "{\"path\":\"/y/f2\"}"},
    };
    CHECK(agent::should_parallelize(p1, &preg));
    std::vector<core::ToolCall> p2 = {
        {"a", "read_file", "{\"path\":\"/x\"}"},
        {"b", "read_file", "{\"path\":\"/x/f1\"}"},
    };
    CHECK(!agent::should_parallelize(p2, &preg));
    std::vector<core::ToolCall> p3 = {
        {"a", "run_terminal", "{\"command\":\"ls\"}"},
        {"b", "read_file", "{\"path\":\"/y\"}"},
    };
    CHECK(!agent::should_parallelize(p3, &preg));   // Exclusive: the shell owns the machine
    std::vector<core::ToolCall> p4 = {{"a", "read_file", "{\"path\":\"/x\"}"}};
    CHECK(!agent::should_parallelize(p4, &preg));
    std::vector<core::ToolCall> p5 = {{"a", "weird", "{}"}, {"b", "weird2", "{}"}};
    CHECK(!agent::should_parallelize(p5, &preg));   // unregistered: no contract
    std::vector<core::ToolCall> p6 = {
        {"a", "srv_read", "{\"path\":\"/x\"}"},
        {"b", "srv_read", "{\"path\":\"/y\"}"},
    };
    CHECK(!agent::should_parallelize(p6, &preg));   // MCP: legacy mode, never supervised
    std::vector<core::ToolCall> p7 = {
        {"a", "read_file", "{\"path\":\"/x\"}"},
        {"b", "read_file", "not json"},
    };
    CHECK(!agent::should_parallelize(p7, &preg));   // cut arguments run alone
    CHECK(!agent::should_parallelize(p1, nullptr)); // no registry: no contract known
    return 0;
}

static int test_run_loop() {
    tools::ToolRegistry reg;
    tools::ToolEntry echo;
    echo.name = "echo";
    echo.handler = [](const Json& args) { return std::string("echoed:") + core::json_dump(args); };
    reg.register_tool(echo);
    tools::ToolEntry rf;
    rf.name = "read_file";
    rf.handler = [](const Json&) { return std::string("file-contents"); };
    reg.register_tool(rf);

    Mock mock;
    agent::Agent a;
    a.registry = &reg;
    a.llm = &mock;
    a.max_iterations = 10;
    a.tool_delay = 0.0;
    a.system_prompt = "sys";

    std::string final = a.run("hello");
    CHECK(final == "done");
    CHECK(a.api_call_count == 2);
    CHECK(a.budget->used == 2);
    CHECK(mock.calls == 2);
    return 0;
}

static int test_max_iterations() {
    tools::ToolRegistry reg;
    tools::ToolEntry echo;
    echo.name = "echo";
    echo.handler = [](const Json&) { return std::string("r"); };
    reg.register_tool(echo);

    struct AlwaysTool : agent::LLMClient {
        int n = 0;
        core::Message chat(const std::vector<core::Message>&, const core::Json& tools) override {
            ++n;
            if (tools.type == Json::Arr && tools.arr.empty()) {
                core::Message m;
                m.role = "assistant";
                m.content = "final summary";
                m.finish_reason = "stop";
                return m;
            }
            core::Message m;
            m.role = "assistant";
            m.tool_calls = {{"t1", "echo", "{}"}};
            return m;
        }
    } always;

    agent::Agent a;
    a.registry = &reg;
    a.llm = &always;
    a.max_iterations = 2;
    a.tool_delay = 0.0;

    std::string final = a.run("go");
    CHECK(final == "final summary");
    CHECK(a.api_call_count == 2);
    CHECK(always.n == 3);
    return 0;
}

// A request the server refused for the window goes out once more, rebuilt by the context engine: not repeated
// unchanged (the same prompt fails the same way), not retried forever.
struct Refusing : agent::LLMClient {
    int calls = 0, refuse = 1;   // refuse: how many calls fail before one answers
    core::Message chat(const std::vector<core::Message>&, const core::Json&) override {
        if (++calls <= refuse)
            throw std::runtime_error("HTTP 400: request exceeds the context window: prompt (61447 tokens) leaves no "
                                     "room to answer in the context (61337); requests are never truncated");
        core::Message m;
        m.role = "assistant";
        m.content = "done";
        m.finish_reason = "stop";
        return m;
    }
};

struct Rebuilder : agent::ContextEngine {
    bool fixes = true;
    int overflows = 0, payloads = 0, steered = 0;
    void begin_turn(const std::string&) override {}
    std::vector<core::Message> payload() override {
        ++payloads;
        core::Message u;
        u.role = "user";
        u.content = "go";
        return {u};
    }
    core::Json tools() override { return core::json_arr(); }
    void on_assistant(const core::Message&) override {}
    void on_tool_results(const std::vector<core::Message>&) override {}
    void after_tools() override {}
    void on_steering(const std::vector<core::Message>& notes) override { steered += static_cast<int>(notes.size()); }
    void end_turn(const std::string&, bool) override {}
    bool on_overflow(const std::string&) override {
        ++overflows;
        return fixes;
    }
};

// The delegate child's wire: no engine, so the loop's own window is the transcript. It refuses
// the third call for the window -- by then two tool rounds are on the tape, so there is a past to
// collapse -- and records what each call actually sent.
struct WindowRefuser : agent::LLMClient {
    int calls = 0;
    std::vector<size_t> payload_sizes;
    bool saw_collapse_line = false;
    core::Message chat(const std::vector<core::Message>& msgs, const core::Json&) override {
        payload_sizes.push_back(msgs.size());
        for (const auto& m : msgs)
            if (m.content.find("adjusted directly") != std::string::npos) saw_collapse_line = true;
        ++calls;
        if (calls == 3)
            throw std::runtime_error("HTTP 400: the prompt needs 5888 positions, the K/V pool holds 4096 "
                                     "positions in all and the other slots take 1024 of them");
        if (calls <= 2) {
            core::Message m;
            m.role = "assistant";
            m.tool_calls = {{"c" + std::to_string(calls), "echo", "{\"x\":1}"}};
            return m;
        }
        core::Message m;
        m.role = "assistant";
        m.content = "done";
        m.finish_reason = "stop";
        return m;
    }
};

static int test_overflow_retry() {
    {   // the engine rebuilt the history: one more call, which answers
        Refusing llm;
        Rebuilder ctx;
        agent::Agent a;
        a.llm = &llm;
        a.context = &ctx;
        CHECK(a.run("go") == "done");
        CHECK(llm.calls == 2 && ctx.overflows == 1 && ctx.payloads == 2 && a.api_call_count == 1);
    }
    {   // the engine could not make room: the error stands, nothing is sent again
        Refusing llm;
        Rebuilder ctx;
        ctx.fixes = false;
        agent::Agent a;
        a.llm = &llm;
        a.context = &ctx;
        bool thrown = false;
        try {
            a.run("go");
        } catch (const std::runtime_error& e) {
            thrown = std::string(e.what()).find("exceeds the context window") != std::string::npos;
        }
        CHECK(thrown && llm.calls == 1 && ctx.overflows == 1);
    }
    {   // refused again after the rebuild: one retry, then the error (never a loop)
        Refusing llm;
        llm.refuse = 5;
        Rebuilder ctx;
        agent::Agent a;
        a.llm = &llm;
        a.context = &ctx;
        bool thrown = false;
        try {
            a.run("go");
        } catch (const std::runtime_error&) {
            thrown = true;
        }
        CHECK(thrown && llm.calls == 2 && ctx.overflows == 1);
    }
    {   // without a context engine an error is the caller's, as before
        Refusing llm;
        agent::Agent a;
        a.llm = &llm;
        bool thrown = false;
        try {
            a.run("go");
        } catch (const std::runtime_error&) {
            thrown = true;
        }
        CHECK(thrown && llm.calls == 1);
    }
    return 0;
}

// The delegate child's path end to end: no engine, the loop's window is the transcript, a window
// refusal collapses the past and the shorter transcript goes back out -- the child is answered
// instead of dying on the HTTP 400.
static int test_delegate_window() {
    tools::ToolRegistry reg;
    tools::ToolEntry echo;
    echo.name = "echo";
    echo.handler = [](const Json&) { return std::string("r"); };
    reg.register_tool(echo);

    WindowRefuser llm;
    agent::Agent a;
    a.registry = &reg;
    a.llm = &llm;
    a.max_iterations = 10;
    a.tool_delay = 0.0;
    // no context engine: the loop's own window is the transcript (the delegate child)

    CHECK(a.run("go") == "done");
    CHECK(llm.calls == 4);                              // two tool rounds, one refusal, one answer
    CHECK(llm.payload_sizes.size() == 4);
    CHECK(llm.payload_sizes[3] < llm.payload_sizes[2]); // the retry went out shorter than the refusal
    CHECK(llm.saw_collapse_line);                       // the collapse named what ran
    return 0;
}

// A gate can refuse a call before it runs: the model gets the gate's text as that call's result, the
// handler never runs, the rest of the batch does. Sequential and parallel batches alike.
struct OneRefusal : agent::ToolGate {
    std::string name;   // refuses the first call of this tool
    int seen = 0;
    bool refused = false;
    std::optional<std::string> veto(const core::ToolCall& c) override {
        ++seen;
        if (c.name == name && !refused) {
            refused = true;
            return std::string("{\"error\":\"[rule held] not like this\"}");
        }
        return std::nullopt;
    }
};

struct TwoCalls : agent::LLMClient {
    std::string a, b;
    std::string args_a, args_b;
    int round = 0;
    core::Message chat(const std::vector<core::Message>&, const core::Json&) override {
        core::Message m;
        m.role = "assistant";
        if (round++ == 0) {
            m.tool_calls = {{"c1", a, args_a}, {"c2", b, args_b}};
            return m;
        }
        m.content = "done";
        m.finish_reason = "stop";
        return m;
    }
};

static int run_gate_case(const std::string& a, const std::string& args_a, const std::string& b, const std::string& args_b, const char* label) {
    tools::ToolRegistry reg;
    std::atomic<int> ran_a{0}, ran_b{0};
    for (const auto& [name, counter] : {std::pair<std::string, std::atomic<int>*>{a, &ran_a}, std::pair<std::string, std::atomic<int>*>{b, &ran_b}}) {
        if (name == b && a == b) continue;
        tools::ToolEntry e;
        e.name = name;
        e.handler = [counter](const Json&) {
            ++*counter;
            return std::string("{\"ok\":true}");
        };
        reg.register_tool(e);
    }
    TwoCalls llm;
    llm.a = a;
    llm.b = b;
    llm.args_a = args_a;
    llm.args_b = args_b;
    OneRefusal gate;
    gate.name = a;
    agent::Agent ag;
    ag.registry = &reg;
    ag.llm = &llm;
    ag.gate = &gate;
    ag.tool_delay = 0.0;
    std::vector<std::string> results;
    ag.step_hook = [&](const core::Message& m) {
        if (m.role == "tool") results.push_back(m.content);
    };
    const std::string final = ag.run("go");
    if (final != "done" || gate.seen != 2 || ran_a != 0 || ran_b != 1 || results.size() != 2 ||
        results[0].find("[rule held]") == std::string::npos || results[1].find("ok") == std::string::npos) {
        std::cerr << "FAIL: gate " << label << ": final=" << final << " seen=" << gate.seen << " ran_a=" << ran_a << " ran_b=" << ran_b << " results=" << results.size() << "\n";
        return 1;
    }
    return 0;
}

static int test_gate() {
    if (run_gate_case("echo", "{\"x\":1}", "weird", "{}", "sequential batch")) return 1;
    if (run_gate_case("read_file", "{\"path\":\"/x/f1\"}", "list_dir", "{\"path\":\"/y\"}", "parallel batch")) return 1;
    {   // no gate: as before
        tools::ToolRegistry reg;
        std::atomic<int> ran{0};
        tools::ToolEntry e;
        e.name = "echo";
        e.handler = [&](const Json&) {
            ++ran;
            return std::string("{}");
        };
        reg.register_tool(e);
        TwoCalls llm;
        llm.a = "echo";
        llm.b = "echo";
        llm.args_a = "{\"x\":1}";
        llm.args_b = "{\"x\":2}";
        agent::Agent ag;
        ag.registry = &reg;
        ag.llm = &llm;
        ag.tool_delay = 0.0;
        if (ag.run("go") != "done" || ran != 2) {
            std::cerr << "FAIL: no gate changes nothing\n";
            return 1;
        }
    }
    return 0;
}

// Mid-turn steering: input typed while a turn runs enters the NEXT call, after this
// round's tool results. It is a user message, not the turn's question and not a
// retrieval note; a turn that never reaches a round boundary never pulls it, and an
// interrupt stops the pull without discarding what was typed.
struct SteerScript : agent::LLMClient {
    std::vector<std::vector<std::string>> sent;   // per call: "role:content" of everything sent
    int round = 0;
    core::Message chat(const std::vector<core::Message>& msgs, const core::Json&) override {
        std::vector<std::string> seen;
        for (const auto& m : msgs) seen.push_back(m.role + ":" + m.content);
        sent.push_back(seen);
        core::Message m;
        m.role = "assistant";
        if (round++ == 0) {
            m.tool_calls = {{"c1", "echo", "{}"}};
            return m;
        }
        m.content = "done";
        m.finish_reason = "stop";
        return m;
    }
};

struct OrderSpy : agent::ContextEngine {
    std::vector<std::string> events;
    std::vector<std::string> steered;
    void begin_turn(const std::string&) override { events.push_back("begin"); }
    std::vector<core::Message> payload() override {
        events.push_back("payload");
        core::Message u;
        u.role = "user";
        u.content = "go";
        return {u};
    }
    core::Json tools() override { return core::json_arr(); }
    void on_assistant(const core::Message&) override { events.push_back("assistant"); }
    void on_tool_results(const std::vector<core::Message>&) override { events.push_back("results"); }
    void after_tools() override { events.push_back("after_tools"); }
    void on_steering(const std::vector<core::Message>& notes) override {
        events.push_back("steering");
        for (const auto& m : notes) steered.push_back(m.content);
    }
    void end_turn(const std::string&, bool) override { events.push_back("end"); }
};

// A registry per case, as every other test in this file builds one: the loop owns
// nothing of it, so sharing one across cases would make one case's state another's.
static tools::ToolRegistry make_echo() {
    tools::ToolRegistry reg;
    tools::ToolEntry echo;
    echo.name = "echo";
    echo.handler = [](const Json&) { return std::string("echoed"); };
    reg.register_tool(echo);
    return reg;
}

static int test_steering() {
    // The engine path: steering lands between the tool results and the next call.
    {
        OrderSpy ctx;
        SteerScript llm;
        agent::Agent a;
        tools::ToolRegistry reg = make_echo();
        a.registry = &reg;
        a.llm = &llm;
        a.context = &ctx;
        a.max_iterations = 10;
        a.tool_delay = 0.0;
        int pulls = 0;
        a.steer_hook = [&] {
            ++pulls;
            return pulls == 1 ? std::vector<std::string>{"stop, use the bounded grep"}
                              : std::vector<std::string>{};
        };
        CHECK(a.run("go") == "done");
        CHECK(pulls == 1);                                    // pulled once, at the round boundary
        CHECK(ctx.steered.size() == 1);
        CHECK(ctx.steered[0] == "stop, use the bounded grep");
        const std::vector<std::string> want = {"begin", "payload", "assistant", "results",
                                              "after_tools", "steering", "payload", "assistant", "end"};
        if (ctx.events != want) {
            std::cerr << "FAIL: engine order · got";
            for (const auto& e : ctx.events) std::cerr << " " << e;
            std::cerr << "\n";
            return 1;
        }                                            // steering after the results, before the next call
        CHECK(llm.sent.size() == 2);
    }

    // Without an engine the loop's own transcript carries it, in order: the tool
    // result first, the operator's new words last.
    {
        SteerScript llm;
        agent::Agent a;
        tools::ToolRegistry reg = make_echo();
        a.registry = &reg;
        a.llm = &llm;
        a.system_prompt = "sys";
        a.max_iterations = 10;
        a.tool_delay = 0.0;
        int pulls = 0;
        a.steer_hook = [&] {
            ++pulls;
            return pulls == 1 ? std::vector<std::string>{"redirect"} : std::vector<std::string>{};
        };
        CHECK(a.run("hello") == "done");
        CHECK(pulls == 1);
        CHECK(llm.sent[0].back() == "user:hello");           // the first call: only the question
        const auto& second = llm.sent[1];
        CHECK(second[0] == "system:sys" && second[1] == "user:hello");
        CHECK(second[2] == "assistant:" && second[3] == "tool:echoed");
        CHECK(second.back() == "user:redirect");             // newest words last
        CHECK(second.size() == 5);
    }

    // A turn that answers without tools has no round boundary: nothing is pulled,
    // so typed input is not folded into a turn that already finished.
    {
        struct Answer : agent::LLMClient {
            int calls = 0;
            core::Message chat(const std::vector<core::Message>&, const core::Json&) override {
                ++calls;
                core::Message m;
                m.role = "assistant";
                m.content = "answered";
                m.finish_reason = "stop";
                return m;
            }
        } answer;
        agent::Agent a;
        a.llm = &answer;
        int pulls = 0;
        a.steer_hook = [&] { ++pulls; return std::vector<std::string>{"too late"}; };
        CHECK(a.run("go") == "answered" && answer.calls == 1 && pulls == 0);
    }

    // An interrupt at the boundary stops the pull; it does not inject, and the
    // typed input stays where the idle loop can still send it.
    {
        SteerScript llm;
        OrderSpy ctx;
        agent::Agent a;
        tools::ToolRegistry reg = make_echo();
        a.registry = &reg;
        a.llm = &llm;
        a.context = &ctx;
        a.max_iterations = 10;
        a.tool_delay = 0.0;
        int pulls = 0;
        a.steer_hook = [&] {
            ++pulls;
            a.interrupt_requested = true;   // Esc at the boundary, nothing typed
            return std::vector<std::string>{};
        };
        a.run("go");
        CHECK(pulls == 1 && llm.round == 1 && ctx.steered.empty());
        CHECK(ctx.events.back() == "end");
        CHECK(ctx.events.size() == 6);   // begin, payload, assistant, results, after_tools, end
    }
    return 0;
}

// ---- W12: fabric authority, ToolGate parity, and cross-batch budgets ----

static int test_fabric_authority_and_gate() {
    // 1. Fabric enabled + ToolGate: gate vetoes once, never bypassed, never
    //    double-fired, even when an unclassified tool declines to legacy.
    {
        tools::ToolRegistry reg;
        std::atomic<int> writes{0}, unknowns{0};
        {
            tools::ToolEntry e;
            e.name = "write_file";
            e.handler = [&](const Json&) { ++writes; return std::string("{\"ok\":true}"); };
            reg.register_tool(e);
        }
        {
            tools::ToolEntry e;
            e.name = "mcp_custom";  // unclassified -> declines to legacy
            e.handler = [&](const Json&) { ++unknowns; return std::string("{\"ok\":true}"); };
            reg.register_tool(e);
        }
        TwoCalls llm;
        llm.a = "write_file";
        llm.args_a = "{\"path\":\"/ws/a.txt\"}";
        llm.b = "mcp_custom";
        llm.args_b = "{}";
        OneRefusal gate;
        gate.name = "write_file";
        agent::Agent ag;
        ag.registry = &reg;
        ag.llm = &llm;
        ag.gate = &gate;
        ag.fabric_enabled = true;
        ag.fabric_grants = {execution::CapabilityGrant{"files.write", "/ws", "operator", 0, 0}};
        std::vector<std::string> results;
        ag.step_hook = [&](const core::Message& m) {
            if (m.role == "tool") results.push_back(m.content);
        };
        CHECK(ag.run("go") == "done");
        CHECK(gate.seen == 2);     // each call gated exactly once (not re-gated after decline)
        CHECK(writes == 0);        // vetoed write never ran
        CHECK(unknowns == 1);      // unclassified sibling ran via legacy
        CHECK(results.size() == 2);
        CHECK(results[0].find("[rule held]") != std::string::npos);
        CHECK(results[1].find("ok") != std::string::npos);
    }

    // 2. Fabric enabled + missing grant: fails closed, never downgrades to legacy.
    {
        tools::ToolRegistry reg;
        std::atomic<int> writes{0};
        tools::ToolEntry e;
        e.name = "write_file";
        e.handler = [&](const Json&) { ++writes; return std::string("{\"ok\":true}"); };
        reg.register_tool(e);

        struct OneWrite : agent::LLMClient {
            int round = 0;
            core::Message chat(const std::vector<core::Message>&, const core::Json&) override {
                core::Message m;
                m.role = "assistant";
                if (round++ == 0) {
                    m.tool_calls = {{"c1", "write_file", "{\"path\":\"/ws/a.txt\"}"}};
                    return m;
                }
                m.content = "done";
                m.finish_reason = "stop";
                return m;
            }
        } llm;

        agent::Agent ag;
        ag.registry = &reg;
        ag.llm = &llm;
        ag.fabric_enabled = true;
        // No grants at all!
        std::vector<std::string> results;
        ag.step_hook = [&](const core::Message& m) {
            if (m.role == "tool") results.push_back(m.content);
        };
        CHECK(ag.run("go") == "done");
        CHECK(writes == 0);
        CHECK(results.size() == 1);
        CHECK(results[0].find("execution refused") != std::string::npos);
    }

    // 3. Cross-batch grant budget: budget=1 allows round 1 write (with real
    //    file created so W14 verification passes) and refuses round 2.
    {
        namespace fs = std::filesystem;
        const char* env_tmp = std::getenv("DD_TEST_TMP");
        std::error_code ec;
        const fs::path ws =
            fs::absolute(fs::path(env_tmp && *env_tmp ? env_tmp : "build/tmp") /
                         ("agloop-w12-" + std::to_string(::getpid())),
                         ec);
        fs::create_directories(ws, ec);
        const std::string p1 = (ws / "a.txt").string();
        const std::string p2 = (ws / "b.txt").string();

        tools::ToolRegistry reg;
        std::atomic<int> writes{0};
        tools::ToolEntry e;
        e.name = "write_file";
        e.handler = [&](const Json& args) {
            ++writes;
            if (const Json* p = core::json_get(args, "path"); p && p->type == Json::Str)
                std::ofstream(p->str) << "ok";
            return std::string("{\"ok\":true}");
        };
        reg.register_tool(e);

        struct TwoWriteRounds : agent::LLMClient {
            std::string p1, p2;
            int round = 0;
            core::Message chat(const std::vector<core::Message>&, const core::Json&) override {
                core::Message m;
                m.role = "assistant";
                if (round == 0) {
                    ++round;
                    m.tool_calls = {{"c1", "write_file", "{\"path\":\"" + p1 + "\"}"}};
                    return m;
                }
                if (round == 1) {
                    ++round;
                    m.tool_calls = {{"c2", "write_file", "{\"path\":\"" + p2 + "\"}"}};
                    return m;
                }
                m.content = "done";
                m.finish_reason = "stop";
                return m;
            }
        } llm;
        llm.p1 = p1;
        llm.p2 = p2;

        agent::Agent ag;
        ag.registry = &reg;
        ag.llm = &llm;
        ag.fabric_enabled = true;
        ag.fabric_grants = {
            execution::CapabilityGrant{"files.write", ws.string(), "operator", 0, 1}};
        std::vector<std::string> results;
        ag.step_hook = [&](const core::Message& m) {
            if (m.role == "tool") results.push_back(m.content);
        };
        CHECK(ag.run("go") == "done");
        CHECK(writes == 1);
        CHECK(results.size() == 2);
        CHECK(results[0].find("\"ok\"") != std::string::npos);
        CHECK(results[1].find("grant_budget_exceeded") != std::string::npos);
        CHECK(ag.last_fabric_refused);
        CHECK(ag.last_fabric_decline_reason.find("grant_budget_exceeded") != std::string::npos);
        fs::remove_all(ws, ec);
    }

    // 4. W16: Agent::interrupt_requested propagates into Coordinator/Scheduler
    //    between nodes in a batch; notice hook surfaces decline/refusal reasons.
    {
        namespace fs = std::filesystem;
        const char* env_tmp = std::getenv("DD_TEST_TMP");
        std::error_code ec;
        const fs::path ws =
            fs::absolute(fs::path(env_tmp && *env_tmp ? env_tmp : "build/tmp") /
                         ("agloop-w16-" + std::to_string(::getpid())),
                         ec);
        fs::create_directories(ws, ec);
        const std::string p1 = (ws / "one.txt").string();
        const std::string p2 = (ws / "two.txt").string();

        tools::ToolRegistry reg;
        std::atomic<int> writes{0};
        agent::Agent ag;
        tools::ToolEntry e;
        e.name = "write_file";
        e.handler = [&](const Json& args) {
            ++writes;
            if (const Json* p = core::json_get(args, "path"); p && p->type == Json::Str)
                std::ofstream(p->str) << "ok";
            // Interrupt after first write completes: second write in batch must cancel.
            ag.interrupt_requested.store(true, std::memory_order_release);
            return std::string("{\"ok\":true}");
        };
        reg.register_tool(e);

        struct TwoSameBatch : agent::LLMClient {
            std::string p1, p2;
            int round = 0;
            core::Message chat(const std::vector<core::Message>&, const core::Json&) override {
                core::Message m;
                m.role = "assistant";
                if (round++ == 0) {
                    m.tool_calls = {
                        {"c1", "write_file", "{\"path\":\"" + p1 + "\"}"},
                        {"c2", "write_file", "{\"path\":\"" + p2 + "\"}"},
                    };
                    return m;
                }
                m.content = "done";
                m.finish_reason = "stop";
                return m;
            }
        } llm;
        llm.p1 = p1;
        llm.p2 = p2;

        ag.registry = &reg;
        ag.llm = &llm;
        ag.fabric_enabled = true;
        ag.fabric_workspace = ws.string();
        ag.fabric_source_revision = "rev123";
        ag.fabric_grants = {
            execution::CapabilityGrant{"files.write", ws.string(), "operator", 0, 0}};
        std::vector<std::string> results;
        ag.step_hook = [&](const core::Message& m) {
            if (m.role == "tool") results.push_back(m.content);
        };
        ag.run("go");
        CHECK(writes == 1);
        CHECK(results.size() == 2);
        CHECK(results[0].find("\"ok\"") != std::string::npos);
        CHECK(results[1].find("cancelled") != std::string::npos);
        fs::remove_all(ws, ec);
    }

    return 0;
}

// W17 (Phase 1): the proposal tool is intercepted in execute_tool_calls,
// before registry dispatch. A4: a valid proposal runs through the existing
// scheduler and the single result carries the original call_id (I1). A5: a
// malformed proposal returns an error verdict and never falls back to legacy
// dispatch (I3).
static int test_proposal_intercept() {
    namespace fs = std::filesystem;
    const char* env_tmp = std::getenv("DD_TEST_TMP");
    std::error_code ec;
    const fs::path ws =
        fs::absolute(fs::path(env_tmp && *env_tmp ? env_tmp : "build/tmp") /
                     ("agloop-w17-" + std::to_string(::getpid())),
                     ec);
    fs::create_directories(ws, ec);

    // A write tool the proposal's node can run.
    tools::ToolRegistry reg;
    std::atomic<int> writes{0};
    tools::ToolEntry e;
    e.name = "fx_write";
    e.contract = {tools::Effect::WriteFs, tools::Retry::Idempotent, tools::Parallel::PathScoped};
    core::Json params = core::json_obj();
    core::Json props = core::json_obj();
    core::Json path = core::json_obj();
    core::obj_set(path, "type", core::json_str("string"));
    core::obj_set(props, "path", path);
    core::obj_set(params, "type", core::json_str("object"));
    core::obj_set(params, "properties", props);
    core::Json required = core::json_arr();
    core::arr_push(required, core::json_str("path"));
    core::obj_set(params, "required", required);
    core::Json schema = core::json_obj();
    core::obj_set(schema, "description", core::json_str("d"));
    core::obj_set(schema, "parameters", params);
    e.schema = schema;
    e.handler = [&](const Json&) { ++writes; return std::string("{\"ok\":true}"); };
    reg.register_tool(e);

    // Build a proposal in the shape parse_proposal() accepts: one node running
    // `tool` with a "path" argument.
    auto build_proposal = [](const std::string& tool, const std::string& path) {
        core::Json task = core::json_obj();
        core::obj_set(task, "id", core::json_str("model-task-id"));  // present but overwritten (I2)
        core::obj_set(task, "requested_outcome", core::json_str("test outcome"));
        core::Json crit = core::json_arr();
        core::arr_push(crit, core::json_str("task:all_committed"));
        core::obj_set(task, "acceptance_criteria", crit);
        core::Json node = core::json_obj();
        core::obj_set(node, "id", core::json_str("n0"));
        core::obj_set(node, "tool", core::json_str(tool));
        core::Json args = core::json_obj();
        core::obj_set(args, "path", core::json_str(path));
        core::obj_set(node, "arguments", args);
        core::Json checks = core::json_arr();
        core::arr_push(checks, core::json_str("result:ok"));
        core::obj_set(node, "acceptance_checks", checks);
        core::Json nodes = core::json_arr();
        core::arr_push(nodes, node);
        core::Json proposal = core::json_obj();
        core::obj_set(proposal, "task", task);
        core::obj_set(proposal, "nodes", nodes);
        return core::json_dump(proposal);
    };

    // A4: a valid proposal executes; the single result carries the call_id.
    {
        struct ProposalLLM : agent::LLMClient {
            std::string args;
            int round = 0;
            core::Message chat(const std::vector<core::Message>&, const core::Json&) override {
                core::Message m;
                m.role = "assistant";
                if (round++ == 0) {
                    m.tool_calls = {{"prop_call_1", execution::kProposalToolName, args}};
                    return m;
                }
                m.content = "done";
                m.finish_reason = "stop";
                return m;
            }
        } llm;
        llm.args = build_proposal("fx_write", (ws / "a.txt").string());

        agent::Agent ag;
        ag.registry = &reg;
        ag.llm = &llm;
        ag.tool_delay = 0.0;
        ag.fabric_enabled = true;
        ag.fabric_workspace = ws.string();
        ag.fabric_journal_dir = (ws / "journals").string();
        ag.fabric_source_revision = "rev123";
        ag.fabric_grants = {execution::CapabilityGrant{"files.write", ws.string(), "operator", 0, 0}};

        std::vector<std::string> results;
        std::vector<std::string> call_ids;
        ag.step_hook = [&](const core::Message& m) {
            if (m.role == "tool") {
                results.push_back(m.content);
                call_ids.push_back(m.tool_call_id);
            }
        };
        CHECK(ag.run("go") == "done");
        CHECK(results.size() == 1);           // I1: exactly one result for the call
        CHECK(call_ids.size() == 1);
        CHECK(call_ids[0] == "prop_call_1");  // the original call_id is carried
        CHECK(results[0].find("task_id") != std::string::npos);  // it ran
        CHECK(writes == 1);
    }

    // A5: a malformed proposal (no nodes) returns an error verdict; the
    // proposal path never falls back to legacy dispatch (I3).
    {
        struct BadProposalLLM : agent::LLMClient {
            int round = 0;
            core::Message chat(const std::vector<core::Message>&, const core::Json&) override {
                core::Message m;
                m.role = "assistant";
                if (round++ == 0) {
                    core::Json task = core::json_obj();
                    core::obj_set(task, "id", core::json_str("model-task-id"));
                    core::obj_set(task, "requested_outcome", core::json_str("x"));
                    core::Json crit = core::json_arr();
                    core::arr_push(crit, core::json_str("task:all_committed"));
                    core::obj_set(task, "acceptance_criteria", crit);
                    core::Json proposal = core::json_obj();
                    core::obj_set(proposal, "task", task);
                    core::obj_set(proposal, "nodes", core::json_arr());  // empty: malformed
                    m.tool_calls = {{"prop_call_2", execution::kProposalToolName, core::json_dump(proposal)}};
                    return m;
                }
                m.content = "done";
                m.finish_reason = "stop";
                return m;
            }
        } llm;

        agent::Agent ag;
        ag.registry = &reg;
        ag.llm = &llm;
        ag.tool_delay = 0.0;
        ag.fabric_enabled = true;
        ag.fabric_workspace = ws.string();
        ag.fabric_source_revision = "rev123";
        ag.fabric_grants = {execution::CapabilityGrant{"files.write", ws.string(), "operator", 0, 0}};

        std::vector<std::string> results;
        ag.step_hook = [&](const core::Message& m) {
            if (m.role == "tool") results.push_back(m.content);
        };
        CHECK(ag.run("go") == "done");
        CHECK(results.size() == 1);
        CHECK(results[0].find("error") != std::string::npos);  // error verdict, not legacy
    }

    fs::remove_all(ws, ec);
    return 0;
}

int main() {
    if (test_helpers()) return 1;
    if (test_run_loop()) return 1;
    if (test_max_iterations()) return 1;
    if (test_overflow_retry()) return 1;
    if (test_delegate_window()) return 1;
    if (test_gate()) return 1;
    if (test_steering()) return 1;
    if (test_fabric_authority_and_gate()) return 1;
    if (test_proposal_intercept()) return 1;
    std::cout << "all agent-loop tests passed\n";
    return 0;
}
