// dd::context — the tape keeps every request an exact prefix of the next;
// hygiene, rebase, tool deck and soak behave as the Python harness does.
#include "dd/agent/agent.hpp"
#include "dd/agent/http_llm.hpp"
#include "dd/context/deck.hpp"
#include "dd/context/endpoint.hpp"
#include "dd/context/engine.hpp"
#include "dd/context/maze.hpp"
#include "dd/context/plan.hpp"
#include "dd/context/render.hpp"
#include "dd/context/tape.hpp"
#include "dd/know/router.hpp"
#include "dd/know/skills.hpp"
#include "dd/tools/registry.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace dd;
using namespace dd::context;
using core::Json;
using core::Message;

static int g_fail = 0;
static void chk(bool ok, const std::string& label) {
    if (!ok) { ++g_fail; std::printf("FAIL %s\n", label.c_str()); }
}


// Scratch lives under $DD_TEST_TMP (the Makefile sets it), never in the shared /tmp; one directory per process, gone at exit.
static std::string tmp_root_s() {
    static const std::string s = [] {
        const char* e = std::getenv("DD_TEST_TMP");
        return (std::filesystem::path(e && *e ? e : "build/tmp") / ("ctx-" + std::to_string(::getpid()))).string();
    }();
    return s;
}
static std::string tmp_dir(const std::string& name) {
    const auto p = std::filesystem::path(tmp_root_s()) / name;
    std::error_code ec;
    std::filesystem::create_directories(p, ec);
    return p.string();
}
static struct TmpCleanup {
    std::string dir = tmp_root_s();
    ~TmpCleanup() {
        // destructors run at exit: a throw here would call std::terminate
        try {
            std::error_code ec;
            std::filesystem::remove_all(std::filesystem::path(dir), ec);
        } catch (...) {}
    }
} g_tmp_cleanup;

static unsigned mode_of(const std::string& path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0 ? (st.st_mode & 07777u) : 0xFFFFu;
}

static core::JsonSP jsp(Json v) { return std::make_shared<Json>(std::move(v)); }

static std::vector<std::string> wire(const std::vector<Message>& msgs) {
    std::vector<std::string> out;
    for (const auto& m : msgs) out.push_back(core::json_dump(agent::wire_message(m)));
    return out;
}

static bool is_prefix(const std::vector<std::string>& a, const std::vector<std::string>& b) {
    if (a.size() > b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i] != b[i]) return false;
    return true;
}

static Message assistant_calls(int n, const std::string& tool, const std::string& path, const std::string& reasoning) {
    Message m;
    m.role = "assistant";
    m.reasoning = reasoning;
    m.content = "";
    core::ToolCall c;
    c.id = "call_" + std::to_string(n);
    c.name = tool;
    c.arguments = "{\"path\":\"" + path + "\"}";
    m.tool_calls.push_back(c);
    return m;
}

static Message tool_result(int n, const std::string& content) {
    Message m;
    m.role = "tool";
    m.tool_call_id = "call_" + std::to_string(n);
    m.content = content;
    return m;
}

static void add_tool(tools::ToolRegistry& reg, const std::string& name, const std::string& toolset, bool requires_path) {
    tools::ToolEntry e;
    e.name = name;
    e.toolset = toolset;
    Json props = core::json_obj({{"path", jsp(core::json_obj({{"type", jsp(core::json_str("string"))}}))}});
    Json params = core::json_obj({{"type", jsp(core::json_str("object"))}, {"properties", jsp(props)}});
    if (requires_path) core::obj_set(params, "required", core::json_arr({jsp(core::json_str("path"))}));
    e.schema = core::json_obj({{"description", jsp(core::json_str(name + " does things with " + toolset + " memory graphs"))},
                               {"parameters", jsp(params)}});
    e.handler = [name](const Json& a) {
        const Json* p = core::json_get(a, "path");
        return std::string("{\"tool\":\"") + name + "\",\"path\":\"" + (p ? p->str : "") + "\"}";
    };
    reg.register_tool(e);
}

// A tool-heavy session against the engine, offline (remote endpoint, no maze).
// Returns how many requests were NOT an exact prefix-extension of the previous one.
static int prefix_breaks(bool tape, int* calls_out, std::vector<std::vector<std::string>>* payloads = nullptr) {
    tools::ToolRegistry reg;
    add_tool(reg, "read_file", "", true);
    ToolDeck deck(reg, tools::ToolSearchConfig::from_raw(core::json_obj({{"enabled", jsp(core::json_str("off"))}})));
    deck.arrange({"read_file"});
    Endpoint ep("http://203.0.113.1/v1");   // remote: no probes, no slots
    auto maze = std::make_shared<Maze>("");
    agent::HttpLLM llm;
    EngineConfig cfg;
    cfg.tape = tape;
    cfg.render.window_turns = 3;      // a small head so the window moves turn to turn
    cfg.render.tool_group_ttl = 2;    // groups age out quickly
    cfg.render.reasoning_window = 1;
    cfg.turn_recall = false;
    cfg.prewarm = false;
    const std::string spill = tmp_dir("spill");
    TapeEngine eng(cfg, "you are a test", ep, maze, nullptr, deck, llm, spill);

    int breaks = 0, calls = 0, n = 0;
    std::vector<std::string> prev;
    auto call = [&] {
        const auto p = wire(eng.payload());
        if (!prev.empty() && !is_prefix(prev, p)) ++breaks;
        if (payloads) payloads->push_back(p);
        prev = p;
        ++calls;
    };
    for (int turn = 0; turn < 5; ++turn) {
        eng.begin_turn("turn " + std::to_string(turn) + ": read the files and report what each holds");
        for (int k = 0; k < 3; ++k) {
            call();
            ++n;
            eng.on_assistant(assistant_calls(n, "read_file", "/f" + std::to_string(n),
                                             std::string(1200, static_cast<char>('a' + n % 26))));
            eng.on_tool_results({tool_result(n, "content of /f" + std::to_string(n) + " " + std::string(900, 'x'))});
            eng.after_tools();
        }
        call();
        Message fin;
        fin.role = "assistant";
        fin.content = "turn " + std::to_string(turn) + " done";
        fin.reasoning = std::string(1500, 'r');
        eng.on_assistant(fin);
        eng.end_turn(fin.content, false);
    }
    if (calls_out) *calls_out = calls;
    return breaks;
}

// The agent loop over a tape with a plan set. A plan sent behind the payload is gone at that spot
// on the next call, so a server that only restores checkpoints re-reads from an older one each time.
struct PlanScript : agent::LLMClient {
    std::vector<std::vector<Message>> requests;
    int calls = 0;
    Message chat(const std::vector<Message>& m, const Json&) override {
        requests.push_back(m);
        Message a;
        a.role = "assistant";
        if (++calls % 3) {
            a = assistant_calls(calls, "read_file", "/p" + std::to_string(calls), "think " + std::to_string(calls));
        } else {
            a.content = "done";
            a.finish_reason = "stop";
        }
        return a;
    }
};

struct Forward : agent::ContextEngine {   // the engine without take_ephemeral: what every call sent before
    agent::ContextEngine& e;
    explicit Forward(agent::ContextEngine& x) : e(x) {}
    void begin_turn(const std::string& u) override { e.begin_turn(u); }
    std::vector<Message> payload() override { return e.payload(); }
    Json tools() override { return e.tools(); }
    void on_assistant(const Message& m) override { e.on_assistant(m); }
    void on_tool_results(const std::vector<Message>& r) override { e.on_tool_results(r); }
    void after_tools() override { e.after_tools(); }
    void on_steering(const std::vector<Message>& n) override { e.on_steering(n); }
    void end_turn(const std::string& f, bool i) override { e.end_turn(f, i); }
};

static int plan_breaks(bool engine_takes, int* calls_out, int* late_system, int* carried, int* ledger_items) {
    // What the model sees per call, how many requests are exact extensions of the last, and how
    // many ledger items the session holds: one state on the tape, none behind the payload.
    tools::ToolRegistry reg;
    add_tool(reg, "read_file", "", true);
    ToolDeck deck(reg, tools::ToolSearchConfig::from_raw(core::json_obj({{"enabled", jsp(core::json_str("off"))}})));
    deck.arrange({"read_file"});
    Endpoint ep("http://203.0.113.1/v1");
    agent::HttpLLM llm;
    EngineConfig cfg;
    cfg.turn_recall = false;
    cfg.prewarm = false;
    TapeEngine eng(cfg, "you are a test", ep, std::make_shared<Maze>(""), nullptr, deck, llm, tmp_dir("spill_plan"));
    Forward fwd(eng);
    PlanScript script;
    agent::Agent ag;
    ag.registry = &reg;
    ag.llm = &script;
    ag.context = engine_takes ? static_cast<agent::ContextEngine*>(&eng) : &fwd;
    ag.ephemeral_system_prompt = "[Your active task list was preserved across context compression]\n- [>] 1. wire it (in_progress)";
    ag.run("first: read the files");
    ag.run("second: read them again");
    int breaks = 0;
    *late_system = 0;
    *carried = 0;
    *ledger_items = 0;
    for (size_t i = 0; i < script.requests.size(); ++i) {
        const auto& r = script.requests[i];
        bool has_plan = false;
        for (size_t k = 0; k < r.size(); ++k) {
            if (k >= 1 && r[k].role == "system") ++*late_system;
            if (r[k].content.find("active task list") != std::string::npos) has_plan = true;
        }
        if (has_plan) ++*carried;
        if (i && !is_prefix(wire(script.requests[i - 1]), wire(r))) ++breaks;
    }
    // how many ledger items the session itself holds: the tape appends one per state, the
    // per-call tail appends none
    for (const auto& it : eng.session().items())
        if (it->msg.content.find("active task list") != std::string::npos)
            ++*ledger_items;
    *calls_out = static_cast<int>(script.requests.size());
    return breaks;
}


// A memory that answers locally: enough to prove what the soaker writes, without a pod. One
// writer (the soaker's thread) and one reader (the test, after the soaker is destroyed), which
// is the same order the real queue gives.
struct SinkMemory : Memory {
    std::atomic<int> remembers{0}, edge_count{0};
    std::string last_label, last_content, edge_a, edge_b, edge_type;
    bool configured() const override { return true; }
    bool up() const override { return true; }
    bool probe() override { return true; }
    std::vector<Hit> recall(const std::string&, int, const std::string&) override { return {}; }
    long remember(const std::string& label, const std::string& content) override {
        last_label = label;
        last_content = content;
        return remembers.fetch_add(1, std::memory_order_acq_rel) + 100;
    }
    std::vector<Hit> think(long, int) override { return {}; }
    std::vector<Hit> get(const std::vector<long>&) override { return {}; }
    std::vector<Hit> facts(long, int) override { return {}; }
    std::string intent(const std::string&) override { return {}; }
    std::vector<Hit> labels(const std::string&, int, int) override { return {}; }
    int connect(const std::vector<Edge>& edges) override {
        for (const auto& e : edges) {
            edge_a = e.a;
            edge_b = e.b;
            edge_type = e.type;
            edge_count.fetch_add(1, std::memory_order_acq_rel);
        }
        return static_cast<int>(edges.size());
    }
};

static void plan_close_node_tests(const std::filesystem::path& tmp) {
    // The closure rides the same queue a turn does, and chains to the turn it closes: a recall that
    // lands on it can walk back to the work. The soaker's destructor is the drain.
    auto mem = std::make_shared<SinkMemory>();
    PlanDoc d;
    d.session = "dd-abc";
    d.rev = 4;
    d.unix_s = 1794180991;
    d.done = true;
    d.items = {{"1", "audit", "completed"}};
    {
        Soaker soaker(mem, (tmp / "soak-spool.jsonl").string());
        soaker.turn("dd-abc", "the question", "an answer worth keeping");
        soaker.note("dd-abc", plan_close_label("dd-abc", 4), plan_close_content(d));
        // The worker writes on its own thread; the destructor drains to the SPOOL when it is told
        // to stop, so a test that wants to see the write waits for it (the product has the same
        // property: a node queued at exit is replayed next run, not lost).
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (soaker.stats().written < 2 && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    chk(mem->remembers.load() == 2, "plan close: the turn and the closure are both written");
    chk(mem->last_label == "status:plan:dd-abc:000004", "plan close: the node lands under status:plan:<session>:<rev>");
    chk(mem->last_content.find("plan closed: session dd-abc, revision 4") != std::string::npos,
        "plan close: the node's body is the close record");
    chk(mem->edge_count.load() == 1 && mem->edge_type == "closes" && mem->edge_b == "status:plan:dd-abc:000004",
        "plan close: it is chained to the turn it closes, with an edge that says so");

    // an empty body is not a node: the same guard the plan writer has
    auto m2 = std::make_shared<SinkMemory>();
    {
        Soaker soaker(m2, (tmp / "soak-spool2.jsonl").string());
        soaker.note("dd-abc", "status:plan:dd-abc:000005", "   ");
    }
    chk(m2->remembers.load() == 0, "plan close: an empty body writes nothing");
}

static void plan_tests() {
    // ---- the ledger's labels: one namespace, zero-padded so a walk sorts like the numbers ----
    chk(plan_label("dd-abc", 7) == "ariadne:plan:dd-abc:000007", "plan: the label is the session's, zero-padded");
    {
        std::string session; int rev = 0;
        chk(plan_label_split("ariadne:plan:dd-abc:000007", &session, &rev) && session == "dd-abc" && rev == 7,
            "plan: the label splits back");
        chk(!plan_label_split("auto:turn:dd-abc:6af0", &session, &rev), "plan: a foreign label is not a plan");
    }

    // ---- content -> parse round-trip: the node is written for a reader with none of this code ----
    {
        PlanDoc d;
        d.session = "dd-abc";
        d.rev = 3;
        d.unix_s = 1794180991;
        d.done = false;
        d.items = {{"1", "read the seam", "completed"}, {"2", "fix the cause", "in_progress"}, {"3", "drop it", "cancelled"}};
        const std::string body = plan_content(d);
        chk(body.find("ariadne plan: session dd-abc, revision 3, state open") != std::string::npos,
            "plan: the body names the session, the revision and the state");
        chk(body.find("now: 2. fix the cause") != std::string::npos, "plan: the body says what is in flight");
        PlanDoc back;
        chk(plan_parse(body, &back) && back.session == "dd-abc" && back.rev == 3 && !back.done,
            "plan: the body parses back");
        chk(back.items.size() == 3 && back.items[1].id == "2" && back.items[1].status == "in_progress",
            "plan: every item rides the body with its status");
        d.done = true;
        chk(plan_parse(plan_content(d), &back) && back.done, "plan: a done revision parses as done");
        chk(!plan_parse("nothing to do with a plan\n- [x] 1. x (completed)\n", &back),
            "plan: a body without the header is refused, not half-read");
    }

    // ---- what is open, and what the recall query carries ----
    {
        std::vector<tools::TodoItem> items = {{"1", "a", "completed"}, {"2", "b", "in_progress"}, {"3", "c", "pending"}};
        chk(plan_open(items) == 2, "plan: pending and in_progress are open");
        items[2].status = "cancelled";
        chk(plan_open(items) == 1, "plan: cancelled is closed, like completed");
        const std::string ledger = "- [>] 2. b (in_progress)\n- [x] 1. a (completed)\n- [ ] 4. d (pending)\n";
        const std::string q = plan_open_text(ledger, 300);
        chk(q.find("2. b (in progress)") != std::string::npos && q.find("4. d") != std::string::npos &&
                q.find("1. a") == std::string::npos,
            "plan: the recall query names the open work only");
        std::vector<tools::TodoItem> parsed;
        chk(plan_parse_items(ledger, &parsed) && parsed.size() == 3 && parsed[0].id == "2",
            "plan: the item lines parse in the order the ledger wrote them");
    }

    // ---- the completion node: one recall answers "is that work done, and what was in it" ----
    {
        PlanDoc d;
        d.session = "dd-abc";
        d.rev = 9;
        d.unix_s = 1794180991;
        d.done = true;
        d.items = {{"1", "audit the wiring", "completed"}, {"2", "fix the build default", "completed"},
                   {"3", "drop the stale idea", "cancelled"}};
        chk(plan_close_label("dd-abc", 9) == "status:plan:dd-abc:000009", "plan close: the label is a status node");
        const std::string body = plan_close_content(d);
        chk(body.find("plan closed: session dd-abc, revision 9") != std::string::npos, "plan close: it says the plan closed");
        chk(body.find("3 items (2 done, 1 dropped, 0 open)") != std::string::npos, "plan close: the counts are stated");
        chk(body.find("ariadne:plan:dd-abc:000009") != std::string::npos, "plan close: it points at the revision it closes");
        chk(body.find("No finding was written") != std::string::npos,
            "plan close: with no findings it says so — a gap is not a clean bill");
        const std::string withf = plan_close_content(d, {"bug:the-one", "decision:the-other"});
        chk(withf.find("learned (2 memories written while this plan was open)") != std::string::npos &&
                withf.find("- bug:the-one") != std::string::npos &&
                withf.find("- decision:the-other") != std::string::npos,
            "plan close: the findings the session wrote are named in the closure");
        chk(body.find("- [x] 1. audit the wiring") != std::string::npos &&
                body.find("- [~] 3. drop the stale idea (cancelled)") != std::string::npos,
            "plan close: every item and its final status rides along");
        PlanDoc empty;
        empty.session = "dd-abc";
        empty.done = true;
        chk(plan_close_content(empty).find("items: none") != std::string::npos,
            "plan close: an emptied ledger closes too, and says so");
    }

    // A MazeMaker stand-in for the plan nodes: labels() pages the namespace, get() reads a node.
    struct PlanMemory : Memory {
        std::map<long, std::pair<std::string, std::string>> nodes;   // id -> (label, content)
        bool configured() const override { return true; }
        bool up() const override { return true; }
        bool probe() override { return true; }
        std::vector<Hit> recall(const std::string&, int, const std::string&) override { return {}; }
        long remember(const std::string&, const std::string&) override { return -1; }
        std::vector<Hit> think(long, int) override { return {}; }
        std::vector<Hit> get(const std::vector<long>& ids) override {
            std::vector<Hit> out;
            for (long id : ids) {
                auto it = nodes.find(id);
                if (it == nodes.end()) continue;
                Hit h;
                h.id = id;
                h.label = it->second.first;
                h.content = it->second.second;
                out.push_back(std::move(h));
            }
            return out;
        }
        std::vector<Hit> facts(long, int) override { return {}; }
        std::string intent(const std::string&) override { return {}; }
        std::vector<Hit> labels(const std::string& prefix, int, int) override {
            std::vector<Hit> out;
            for (const auto& [id, v] : nodes) {
                if (v.first.rfind(prefix, 0) != 0) continue;
                Hit h;
                h.id = id;
                h.label = v.first;
                out.push_back(std::move(h));
            }
            return out;
        }
        int connect(const std::vector<Edge>&) override { return 0; }
    };

    // The ledger as the wire delivers it: the model's todo call carries the full list.
    auto ledger_json = [](const std::vector<tools::TodoItem>& its) {
        std::vector<core::JsonSP> arr;
        for (const auto& it : its)
            arr.push_back(std::make_shared<Json>(core::json_obj({
                {"id", std::make_shared<Json>(core::json_str(it.id))},
                {"content", std::make_shared<Json>(core::json_str(it.content))},
                {"status", std::make_shared<Json>(core::json_str(it.status))},
            })));
        return core::json_arr(std::move(arr));
    };

    // ---- scripted mock-model turn: an existing open plan is resumed, not replaced ----
    {
        PlanMemory mem;
        PlanDoc v2;
        v2.session = "dd-abc";
        v2.rev = 2;
        v2.unix_s = 100;
        v2.items = {{"1", "old work", "in_progress"}};
        PlanDoc v3 = v2;
        v3.rev = 3;
        v3.unix_s = 200;
        v3.items = {{"1", "old work", "completed"}, {"2", "new work", "in_progress"}};
        mem.nodes[101] = {plan_label("dd-abc", 2), plan_content(v2)};
        mem.nodes[102] = {plan_label("dd-abc", 3), plan_content(v3)};

        // the read-back takes the newest revision of a session
        PlanDoc doc;
        chk(plan_of(mem, "dd-abc", &doc) && doc.rev == 3,
            "plan: the read-back takes the newest revision");
        chk(doc.items.size() == 2 && doc.items[1].id == "2",
            "plan: the adopted doc carries the open work");

        // boot, as dd_tui.cpp does it: the newest open plan across sessions is adopted into
        // the mirror of the session this run is in
        PlanDoc boot;
        chk(plan_newest_open(mem, &boot) && boot.rev == 3 && boot.session == "dd-abc",
            "plan: boot finds the open plan and takes its newest revision");
        tools::TodoStore todos;
        todos.items = boot.items;
        PlanLog log;
        log.session("dd-run");
        log.adopt(boot);
        chk(log.rev() == 3, "plan: the mirror adopts the revision it read");

        // the model's first todo call re-publishes the ledger it adopted: unchanged, so
        // nothing is written — the plan is resumed, not replaced
        const Json same = ledger_json(todos.items);
        const std::string res = tools::todo_tool(same, false, todos);
        chk(res.find("\"total\": 2") != std::string::npos,
            "plan: the tool ran on the re-published ledger");
        chk(todos.items.size() == 2 && todos.items[1].id == "2",
            "plan: the store holds the adopted ledger");
        PlanDoc again;
        chk(!log.moved(todos.items, 300, &again),
            "plan: an unchanged ledger writes no node — resumed, not replaced");
        chk(mem.nodes.size() == 2, "plan: the maze still holds exactly the two seeded nodes");

        // the model's second todo call rewords one item: one revision above the adopted one,
        // under the session this run is in — a continuation, not a replacement
        std::vector<tools::TodoItem> changed_items = todos.items;
        changed_items[1].content = "new work, refined";
        tools::todo_tool(ledger_json(changed_items), false, todos);
        chk(todos.items.size() == 2 && todos.items[1].content == "new work, refined",
            "plan: the store holds the model's changed ledger");
        chk(log.moved(todos.items, 400, &again) && again.rev == 4 && again.session == "dd-run",
            "plan: the change is one revision above the adopted one, in the running session");
        chk(!again.done, "plan: the continued plan is still open");
        // the publish path dd_tui.cpp takes when moved() says true
        mem.nodes[103] = {plan_label(again.session, again.rev), plan_content(again)};
        chk(mem.nodes.size() == 3, "plan: exactly one node was written for the change");
        PlanDoc back;
        chk(plan_of(mem, "dd-run", &back) && back.rev == 4 && back.items[1].content == "new work, refined",
            "plan: the written node reads back as the continuation");
    }
}

int main() {
    plan_tests();
    {
        const std::filesystem::path ptmp = std::filesystem::temp_directory_path() / ("dd_plan_close_" + std::to_string(::getpid()));
        std::error_code pec;
        std::filesystem::create_directories(ptmp, pec);
        plan_close_node_tests(ptmp);
        std::filesystem::remove_all(ptmp, pec);
    }

    // ---- tape ----
    {   // the plan rides no tail: every request extends the last, before it every one broke
        int calls = 0, late = 0, carried = 0, items = 0;
        const int before = plan_breaks(false, &calls, &late, &carried, &items);
        // The per-call plan is a user turn now, so it never counts as a late SYSTEM message:
        // a system role past index 0 is refused by the template (Qwen3.5 500) — late == 0 is
        // the wire invariant, not a regression. The appended user turn still breaks the cache
        // prefix once per call (the cost that taking the plan onto the tape removes).
        chk(calls == 6 && before == calls - 1 && late == 0 && carried == calls && items == 0,
            "plan behind the payload: every call breaks the prefix (" + std::to_string(before) + " of " + std::to_string(calls) + ")");
        const int after = plan_breaks(true, &calls, &late, &carried, &items);
        chk(after == 0 && carried == calls && items == 1,
            "plan on the tape: no break, every call carries it, one item for " + std::to_string(calls) +
            " calls (" + std::to_string(after) + " breaks, " + std::to_string(items) + " item)");
    }
    {
        Session s("dd-test");
        Message m;
        m.role = "user";
        m.content = "q";
        auto a = s.append(m), b = s.append(m);
        Tape t;
        t.start({a}, {m}, s.generation());
        t.append(b, {m});
        auto r = t.matched({a, b}, s.generation());
        chk(r.first == 2 && r.second == 2, "tape matches by identity");
        auto copy = std::make_shared<Item>(*a);
        chk(t.matched({copy, b}, s.generation()).first == 0, "a copy is another history");
        chk(t.matched({a, b}, s.generation() + 1).first == 0, "another generation is another epoch");
        chk(s.current_user() == 1, "current user");
    }

    // ---- the invariant: 0 prefix breaks with the tape, many without ----
    {
        int calls = 0;
        std::vector<std::vector<std::string>> payloads;
        const int with = prefix_breaks(true, &calls, &payloads);
        const int without = prefix_breaks(false, nullptr);
        std::printf("prefix breaks over %d calls: tape %d, per-call rendering %d\n", calls, with, without);
        chk(with == 0, "tape: every request extends the previous one");
        chk(without > 0, "without the tape the window and TTLs rewrite the middle");
        // nothing rewritten mid-epoch: the oldest groups never collapse while the tape runs
        bool aged = false;
        for (const auto& w : payloads.back()) aged = aged || w.find("[aged out of context]") != std::string::npos;
        chk(!aged, "mid-epoch payloads keep what they first sent");
    }

    // ---- renderer: epoch hygiene ----
    {
        std::vector<std::string> soaked;
        RenderPolicy pol;
        pol.tool_group_ttl = 1;
        pol.reasoning_window = 1;
        bool maze_up = true;
        Spill spill(tmp_dir("render"));
        Renderer r(pol, [&] { return maze_up; }, [&](Item& it) { soaked.push_back(it.msg.reasoning); it.soaked = true; }, &spill);
        Session s("dd-r");
        Message u;
        u.role = "user";
        u.content = "question";
        s.append(u);
        s.append(assistant_calls(1, "read_file", "/old.txt", std::string(1500, 'o')));
        s.append(tool_result(1, "old"));
        s.append(assistant_calls(2, "read_file", "/new.txt", std::string(1500, 'n')));
        s.append(tool_result(2, "new"));
        auto ep = r.epoch(s.items(), 0, "<memory-context>x</memory-context>");
        const auto w = wire(ep.rendered);
        chk(w.size() == 4, "one group collapsed to one line");
        chk(w[0].find("question\\n\\n<memory-context>") != std::string::npos, "recall rides the question");
        chk(w[1].find("[aged out of context] read_file(/old.txt)") != std::string::npos, "collapsed line names the call");
        chk(w[2].find("reasoning_content") != std::string::npos, "newest reasoning kept");
        chk(w[1].find("\"reasoning_content\":\"\"") != std::string::npos,
            "an aged-out turn's line carries an explicit empty reasoning_content (cut: a server keeping its own thinking must not refill it)");
        chk(soaked.size() == 2, "collapsed and current-turn thinking soaked once each");
        // maze down: aged reasoning goes to disk behind a handle
        maze_up = false;
        pol.tool_group_ttl = 8;
        Renderer r2(pol, [&] { return maze_up; }, nullptr, &spill);
        const auto w2 = wire(r2.epoch(s.items(), 0, "").rendered);
        chk(w2[1].find("read_file(\\\"") != std::string::npos && w2[1].find("earlier reasoning") != std::string::npos,
            "dead maze: reasoning spilled behind a read_file handle");

        // preserve_thinking disabled with MazeMaker active: drops ALL reasoning at epoch start
        // (even short blocks under kReasoningSpillMin and even when reasoning_window > 0)
        std::vector<std::string> soaked_np;
        RenderPolicy np = pol;
        np.tool_group_ttl = 8;
        np.reasoning_window = 3;
        np.preserve_thinking = false;
        maze_up = true;
        Session snp("dd-np");
        snp.append(u);
        snp.append(assistant_calls(1, "read_file", "/a.txt", "short thought"));
        snp.append(tool_result(1, "a"));
        snp.append(assistant_calls(2, "read_file", "/b.txt", std::string(1500, 'b')));
        snp.append(tool_result(2, "b"));
        Renderer rnp(np, [&] { return maze_up; }, [&](Item& it) { soaked_np.push_back(it.msg.reasoning); it.soaked = true; }, &spill);
        const auto wnp = wire(rnp.epoch(snp.items(), 0, "").rendered);
        chk(wnp.size() == 5 &&
                wnp[1].find("\"reasoning_content\":\"\"") != std::string::npos &&
                wnp[3].find("\"reasoning_content\":\"\"") != std::string::npos &&
                wnp[1].find("short thought") == std::string::npos &&
                wnp[3].find("bbbbbb") == std::string::npos &&
                soaked_np.size() >= 2,
            "preserve_thinking=false with maze up: all prior reasoning (short and long) dropped and soaked");
    }
    {   // capped results
        RenderPolicy pol;
        pol.context_length = 20000;   // 10% share -> 8000 chars
        Renderer r(pol, [] { return true; }, nullptr, nullptr);
        Session s("dd-c");
        s.append(assistant_calls(7, "run_terminal", "/x", ""));
        Message big = tool_result(7, std::string(30000, 'z'));
        auto it = s.append(big);
        const auto out = r.one(*it, false, "", s.items());
        chk(out[0].content.size() < 9000 && out[0].content.find(Renderer::kResultCut) != std::string::npos &&
                out[0].content.find("run a narrower call") != std::string::npos, "an oversized result is cut with a marker");
    }
    {   // sanitize
        Message orphan = tool_result(99, "x");
        Message calls = assistant_calls(5, "a", "/p", "");
        auto out = Renderer::sanitize({orphan, calls});
        chk(out.size() == 2 && out[0].role == "assistant" && out[1].role == "tool" && out[1].tool_call_id == "call_5",
            "orphan result dropped, missing result stubbed");
        core::ToolCall c;
        c.name = "patch";
        c.arguments = "{\"file_path\":\"src/world.cpp\",\"x\":1}";
        chk(Renderer::describe_call(c) == "patch(src/world.cpp)", "describe_call");
        c.arguments = "{}";
        chk(Renderer::describe_call(c) == "patch()", "describe_call empty");
    }

    // ---- rebase ----
    {
        tools::ToolRegistry reg;
        add_tool(reg, "read_file", "", true);
        ToolDeck deck(reg, tools::ToolSearchConfig::from_raw(core::json_obj({{"enabled", jsp(core::json_str("off"))}})));
        deck.arrange({"read_file"});
        Endpoint ep("http://203.0.113.1/v1");
        auto maze = std::make_shared<Maze>("");
        agent::HttpLLM llm;
        EngineConfig cfg;
        cfg.fast_layer_tokens = 10000;   // hard = 9000
        cfg.protect_last_n = 2;
        cfg.turn_recall = false;
        cfg.prewarm = false;
        TapeEngine eng(cfg, "sys", ep, maze, nullptr, deck, llm, tmp_dir("spill"));
        std::vector<std::string> notes;
        eng.take_ephemeral("PLAN: [>] 1. wire the anchor (in_progress)");
        eng.on_note = [&](const std::string& s) { notes.push_back(s); };
        eng.begin_turn("first question, long enough to anchor a short follow-up later on");
        eng.payload();
        for (int i = 1; i <= 4; ++i) {
            eng.on_assistant(assistant_calls(i, "read_file", "/r" + std::to_string(i), ""));
            eng.on_tool_results({tool_result(i, "r" + std::to_string(i))});
            agent::CallStats st;
            st.prompt_tokens = 2000 * i;
            st.completion_tokens = 100;
            eng.on_call(st);
            eng.after_tools();
        }
        // the 4th call reported 8100 tokens: under hard. One more pushes it over, inside the turn.
        agent::CallStats st;
        st.prompt_tokens = 9500;
        eng.on_call(st);
        eng.on_assistant(assistant_calls(5, "read_file", "/r5", ""));
        eng.on_tool_results({tool_result(5, "r5")});
        eng.after_tools();
        const auto& items = eng.session().items();
        chk(eng.session().generation() == 1, "hard watermark inside the turn: one rebase");
        chk(items.size() >= 3 && items[0]->msg.content.rfind("first question", 0) == 0, "the question leads turn 0");
        chk(items[1]->hidden && items[1]->msg.content.find("[rebased]") != std::string::npos &&
                items[1]->msg.content.find("auto:turn:" + eng.session().id()) != std::string::npos,
            "anchor names where the rest is");
        chk(items[1]->msg.content.find("[this turn so far]") != std::string::npos &&
                items[1]->msg.content.find("read_file(/r1)") != std::string::npos,
            "what the turn already ran survives as one line per call");
        chk(items[1]->msg.content.find("[memory unreachable]") != std::string::npos, "a dead maze is said, not hidden");
        // The list is its own item, not a block inside the retrieval anchor: only a separate item
        // can say whether what it carries is the list or the change to it.
        bool plan_anchor = false;
        for (const auto& it : items)
            if (it->plan_mark == Item::PlanAnchor && it->msg.content.find("PLAN: [>] 1. wire the anchor") != std::string::npos)
                plan_anchor = true;
        chk(plan_anchor, "the plan survives the rebase in turn 0, as the epoch's own anchor");
        chk(items.back()->msg.role == "tool" && items.back()->msg.content == "r5", "the protected tail stays");
        const auto p = wire(eng.payload());
        chk(p.size() == 1 + items.size(), "a new epoch renders the rebased history");
        chk(!notes.empty() && notes.back().find("rebase (inside the turn)") != std::string::npos, "rebase announced");
    }
    {   // every ledger state stays on the append-only tape: each must say which one is current. The
        // 2026-11-01 regression: two unlabelled "active task lists" side by side, the stale one first,
        // each claiming it survived a compression that never ran -- and a small model followed it.
        tools::ToolRegistry reg;
        add_tool(reg, "read_file", "", true);
        ToolDeck deck(reg, tools::ToolSearchConfig::from_raw(core::json_obj({{"enabled", jsp(core::json_str("off"))}})));
        deck.arrange({"read_file"});
        Endpoint ep("http://203.0.113.1/v1");
        agent::HttpLLM llm;
        EngineConfig cfg;
        cfg.turn_recall = false;
        cfg.prewarm = false;
        TapeEngine eng(cfg, "sys", ep, std::make_shared<Maze>(""), nullptr, deck, llm, tmp_dir("spill_rev"));
        const std::string old_hdr = "[Your active task list was preserved across context compression]\n";
        eng.begin_turn("plan, then work it");
        eng.take_ephemeral(old_hdr + "- [>] a. read (in_progress)\n- [ ] b. run (pending)");
        eng.payload();
        eng.on_assistant(assistant_calls(1, "read_file", "/r1", ""));
        eng.on_tool_results({tool_result(1, "r1")});
        eng.take_ephemeral(old_hdr + "- [>] b. run (in_progress)");
        eng.take_ephemeral(old_hdr + "- [>] b. run (in_progress)");   // unchanged: no third item
        std::vector<std::string> plans;
        for (const auto& it : eng.session().items())
            if (it->msg.content.find("active task list") != std::string::npos) plans.push_back(it->msg.content);  // plan items are user-role on the tape (see the ledger: role is not the name)
        chk(plans.size() == 2, "one tape item per ledger state, none for an unchanged one (" + std::to_string(plans.size()) + ")");
        chk(plans.size() == 2 && plans[0].find("revision 1 ") != std::string::npos && plans[1].find("revision 2 ") != std::string::npos,
            "each ledger state is numbered in order");
        bool all_rule = !plans.empty(), none_compress = true;
        for (const auto& p : plans) {
            all_rule = all_rule && p.find("A higher revision number wins") != std::string::npos;
            none_compress = none_compress && p.find("preserved across context compression") == std::string::npos;
        }
        chk(all_rule, "every revision says a higher number wins, so a stale one stays true");
        chk(none_compress, "no tape revision claims a compression that never ran");
        chk(plans.size() == 2 && plans[1].find("- [>] b. run (in_progress)") != std::string::npos, "the change itself rides under the label");
    }
    {   // a ticked-off item is appended as what moved, not as a copy of the whole list: revision 1
        // is the anchor that carries the list once, later revisions only say what changed.
        tools::ToolRegistry reg;
        add_tool(reg, "read_file", "", true);
        ToolDeck deck(reg, tools::ToolSearchConfig::from_raw(core::json_obj({{"enabled", jsp(core::json_str("off"))}})));
        deck.arrange({"read_file"});
        Endpoint ep("http://203.0.113.1/v1");
        agent::HttpLLM llm;
        EngineConfig cfg;
        cfg.turn_recall = false;
        cfg.prewarm = false;
        TapeEngine eng(cfg, "sys", ep, std::make_shared<Maze>(""), nullptr, deck, llm, tmp_dir("spill_delta"));
        const std::string hdr = "[Your active task list was preserved across context compression]\n";
        const std::string one = "- [>] 1. read the tape and find where the plan is written (in_progress)\n";
        const std::string two = "- [>] 2. keep the plan anchored at the epoch head, append only what moved (in_progress)\n";
        const std::string three = "- [ ] 3. prove the injected plan rides every call exactly once (pending)\n";
        const std::string four = "- [ ] 4. rerun the context suite and the agent suite (pending)\n";
        const std::string five = "- [ ] 5. rebuild the deployed binary and check the live turn (pending)";
        eng.begin_turn("plan, then work it");
        eng.take_ephemeral(hdr + one + two + three + four + five);
        eng.payload();
        eng.on_assistant(assistant_calls(1, "read_file", "/r1", ""));
        eng.on_tool_results({tool_result(1, "r1")});
        eng.take_ephemeral(hdr + two + three + four + five);            // item 1 done: it leaves the list
        eng.payload();
        eng.on_assistant(assistant_calls(1, "read_file", "/r2", ""));
        eng.on_tool_results({tool_result(1, "r2")});
        eng.take_ephemeral(hdr + "- [>] 3. prove the injected plan rides every call exactly once (in_progress)\n" + four + five);
        std::vector<std::string> plans;
        for (const auto& it : eng.session().items())
            if (it->msg.content.find("active task list") != std::string::npos) plans.push_back(it->msg.content);  // plan items are user-role on the tape (see the ledger: role is not the name)
        chk(plans.size() == 3, "one tape item per ledger state (" + std::to_string(plans.size()) + ")");
        chk(plans.size() == 3 && plans[0].find("- [>] 1. read the tape") != std::string::npos &&
            plans[0].find(five) != std::string::npos, "revision 1 is the anchor: the whole list, once");
        chk(plans.size() == 3 && plans[1].find("- [") == std::string::npos &&
            plans[1].find("No longer listed") != std::string::npos,
            "a revision whose list did not change carries only the note, not the list");
        chk(plans.size() == 3 && plans[1].find("No longer listed") != std::string::npos &&
            plans[1].find("1. read the tape") != std::string::npos, "an item the list stopped naming is said as done or dropped");
        chk(plans.size() == 3 && plans[2].find("- [>] 3. prove the injected plan") != std::string::npos &&
            plans[2].find("No longer listed") != std::string::npos &&
            plans[2].find("- [ ] 4. rerun") == std::string::npos && plans[2].find("- [ ] 5. rebuild") == std::string::npos,
            "the next revision names only its own change");
        long all = 0, anchor = static_cast<long>(plans[0].size());
        for (const auto& p : plans) all += static_cast<long>(p.size());
        chk(all < anchor * 3, "three states cost less than three full copies of the list (" +
                             std::to_string(all) + " vs " + std::to_string(anchor * 3) + " chars)");
    }
    {   // A rebase keeps the newest messages, and the newest revision can be a DELTA: it says what
        // moved and leans on the anchor above it. Until 2026-11-07 the restatement was skipped
        // whenever plan_item_ (always the newest revision) was inside the kept tail -- so a delta
        // survived with its anchor dropped, and the model was handed a change against a list that
        // was no longer on the wire. Presence of an anchor, not of any revision, is the question.
        tools::ToolRegistry reg;
        add_tool(reg, "read_file", "", true);
        ToolDeck deck(reg, tools::ToolSearchConfig::from_raw(core::json_obj({{"enabled", jsp(core::json_str("off"))}})));
        deck.arrange({"read_file"});
        Endpoint ep("http://203.0.113.1/v1");
        agent::HttpLLM llm;
        EngineConfig cfg;
        cfg.turn_recall = false;
        cfg.prewarm = false;
        cfg.protect_last_n = 3;   // the delta rides the tail, the anchor is behind it
        TapeEngine eng(cfg, "sys", ep, std::make_shared<Maze>(""), nullptr, deck, llm, tmp_dir("spill_anchor"));
        const std::string hdr = "[Your active task list was preserved across context compression]\n";
        const std::string three = "- [ ] 3. prove the injected plan rides every call exactly once (pending)\n";
        const std::string four = "- [ ] 4. rerun the context suite and the agent suite (pending)\n";
        const std::string five = "- [ ] 5. rebuild the deployed binary and check the live turn (pending)";
        eng.begin_turn("plan, then work it");
        eng.take_ephemeral(hdr + three + four + five);   // revision 1: the anchor, the whole list
        eng.payload();
        eng.on_assistant(assistant_calls(1, "read_file", "/r1", ""));
        eng.on_tool_results({tool_result(1, "r1")});
        eng.take_ephemeral(hdr + four + five);           // revision 2: a delta, item 3 gone
        eng.payload();
        eng.on_assistant(assistant_calls(2, "read_file", "/r2", ""));
        eng.on_tool_results({tool_result(2, "r2")});
        eng.rebase_now();
        chk(eng.session().generation() == 1, "rebase by hand: one epoch");
        int anchors = 0, deltas = 0;
        std::string anchor_text;
        for (const auto& it : eng.session().items()) {
            if (it->plan_mark == Item::PlanAnchor) { ++anchors; anchor_text = it->msg.content; }
            if (it->plan_mark == Item::PlanDelta) ++deltas;
        }
        chk(anchors == 1 && deltas == 0,
            "the new epoch holds one revision and it is the list, not a delta beside it (" +
                std::to_string(anchors) + " anchor, " + std::to_string(deltas) + " delta)");
        chk(anchors == 1 && anchor_text.find(four) != std::string::npos && anchor_text.find(five) != std::string::npos,
            "the list itself is back on the wire, not only what moved");
        const size_t before = eng.session().items().size();
        eng.take_ephemeral(hdr + four + five);
        chk(eng.session().items().size() == before, "an unchanged list costs no item while its anchor is on the wire");
    }

    {   // a tail of big results gives way: the new epoch lands under half the rebase point
        tools::ToolRegistry reg;
        add_tool(reg, "read_file", "", true);
        ToolDeck deck(reg, tools::ToolSearchConfig::from_raw(core::json_obj({{"enabled", jsp(core::json_str("off"))}})));
        deck.arrange({"read_file"});
        Endpoint ep("http://203.0.113.1/v1");
        agent::HttpLLM llm;
        EngineConfig cfg;
        cfg.fast_layer_tokens = 20000;   // hard 18000, target 9000
        cfg.protect_last_n = 10;
        cfg.turn_recall = false;
        cfg.prewarm = false;
        TapeEngine eng(cfg, "sys", ep, std::make_shared<Maze>(""), nullptr, deck, llm,
                       tmp_dir("spill"));
        eng.begin_turn("read every big file and summarise the lot, one line per file please");
        eng.payload();
        for (int i = 1; i <= 5; ++i) {   // 5 results of ~3.75k tokens each
            eng.on_assistant(assistant_calls(i, "read_file", "/big" + std::to_string(i), ""));
            eng.on_tool_results({tool_result(i, std::string(15000, 'b'))});
        }
        agent::CallStats st;
        st.prompt_tokens = 19000;
        eng.on_call(st);
        eng.after_tools();
        const auto& items = eng.session().items();
        long chars = 0;
        for (const auto& it : items) chars += static_cast<long>(it->msg.content.size());
        chk(eng.session().generation() == 1 && chars / 4 < 9000, "rebased under half the rebase point (" +
                                                                    std::to_string(chars / 4) + " est. tokens)");
        chk(items[1]->msg.content.find("read_file(/big1)") != std::string::npos, "dropped calls are named");
        chk(items.back()->msg.content.size() == 15000, "the newest result stays");
    }

    {   // a rebase that cannot make room is skipped, not repeated every call
        tools::ToolRegistry reg;
        add_tool(reg, "read_file", "", true);
        ToolDeck deck(reg, tools::ToolSearchConfig::from_raw(core::json_obj({{"enabled", jsp(core::json_str("off"))}})));
        deck.arrange({"read_file"});
        Endpoint ep("http://203.0.113.1/v1");
        agent::HttpLLM llm;
        EngineConfig cfg;
        cfg.fast_layer_tokens = 4000;   // high 3200: the question alone is bigger
        cfg.turn_recall = false;
        cfg.prewarm = false;
        TapeEngine eng(cfg, "sys", ep, std::make_shared<Maze>(""), nullptr, deck, llm,
                       tmp_dir("spill"));
        std::vector<std::string> notes;
        eng.on_note = [&](const std::string& s) { notes.push_back(s); };
        eng.begin_turn(std::string(16000, 'q'));
        eng.payload();
        for (int i = 1; i <= 3; ++i) {
            eng.on_assistant(assistant_calls(i, "read_file", "/s" + std::to_string(i), ""));
            eng.on_tool_results({tool_result(i, "small")});
            agent::CallStats st;
            st.prompt_tokens = 4500;
            eng.on_call(st);
            eng.after_tools();
        }
        int skipped = 0;
        for (const auto& n : notes) skipped += n.find("rebase skipped") != std::string::npos;
        chk(eng.session().generation() == 0 && skipped == 1, "no room: skipped once, no rebase loop");
    }

    // ---- tool deck ----
    {
        tools::ToolRegistry reg;
        add_tool(reg, "read_file", "", true);
        add_tool(reg, "mazemaker_recall", "mazemaker", false);
        add_tool(reg, "mazemaker_browse", "mazemaker", false);
        add_tool(reg, "mazemaker_graph", "mazemaker", true);
        auto cfg = tools::ToolSearchConfig::from_raw(core::json_obj(
            {{"enabled", jsp(core::json_bool(true))},
             {"always_load", jsp(core::json_arr({jsp(core::json_str("mazemaker_recall"))}))}}));
        ToolDeck deck(reg, cfg);
        deck.arrange({"read_file"});
        const Json defs = deck.definitions();
        std::vector<std::string> names;
        for (const auto& d : defs.arr)
            if (const Json* f = core::json_get(*d, "function")) names.push_back(core::json_get(*f, "name")->str);
        chk(deck.active() && deck.deferred() == 2 && names.size() == 5, "2 visible + 3 bridges, 2 deferred");
        chk(std::find(names.begin(), names.end(), "mazemaker_browse") == names.end(), "deferred tools stay out of the array");
        const std::string hit = reg.dispatch("tool_search", core::json_obj({{"query", jsp(core::json_str("graph"))}}));
        chk(hit.find("mazemaker_graph") != std::string::npos, "tool_search finds a deferred tool");
        const std::string schema = reg.dispatch("tool_describe", core::json_obj({{"name", jsp(core::json_str("mazemaker_graph"))}}));
        chk(schema.find("\"parameters\"") != std::string::npos, "tool_describe returns the schema");
        const std::string missing = reg.dispatch("tool_call", core::json_obj({{"name", jsp(core::json_str("mazemaker_graph"))}}));
        chk(missing.find("missing required") != std::string::npos, "tool_call checks required arguments");
        const std::string ran = reg.dispatch("tool_call", core::json_obj(
            {{"name", jsp(core::json_str("mazemaker_graph"))},
             {"arguments", jsp(core::json_str("{\"path\":\"/g\"}"))}}));
        chk(ran.find("\"tool\":\"mazemaker_graph\"") != std::string::npos && ran.find("/g") != std::string::npos,
            "tool_call runs the deferred tool");
        chk(reg.dispatch("tool_call", core::json_obj({{"name", jsp(core::json_str("read_file"))}})).find("not a deferrable") !=
                std::string::npos, "a visible tool is called directly");
    }

    // ---- soak ----
    {
        chk(Soaker::label("turn", "dd-1", 0x1f) == "auto:turn:dd-1:1f", "turn label");
        chk(Soaker::label("reasoning", "s", 255) == "auto:reasoning:s:ff", "reasoning label");
        const std::string c = Soaker::turn_content("s1", "hi there", "<think>secret</think>the answer", 0);
        chk(c == "session:s1 @ 1970-01-01T00:00:00Z\n\n=== USER ===\nhi there\n\n=== ASSISTANT ===\nthe answer",
            "turn content, thinking scrubbed");
        chk(Soaker::scrub_think("a<think>b") == "a", "an unclosed think cuts the rest");
        chk(Soaker::non_answer("Operation interrupted: waiting") && Soaker::non_answer("[Request interrupted by user]") &&
                Soaker::non_answer("  ") && !Soaker::non_answer("No response was needed here, so I moved on"),
            "non-answers");
        chk(Soaker::reasoning_content("s", std::string(4000, 'q'), 0).find("…[truncated]") != std::string::npos,
            "long reasoning is cut");
        const std::string spool = tmp_dir("spool") + "/spool.jsonl";
        std::remove(spool.c_str());
        {
            Soaker s(std::make_shared<Maze>("http://127.0.0.1:9/mcp"), spool);   // nothing listens on :9
            s.turn("s", "q", "an answer");
            s.turn("s", "q", "Operation interrupted");
            for (int i = 0; i < 100 && s.stats().spooled + s.stats().written < 1; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            const auto st = s.stats();
            chk(st.queued == 1 && st.skipped == 1 && st.spooled == 1, "dead maze: the turn is spooled, the non-answer skipped");
        }
        std::ifstream in(spool);
        std::string line;
        std::getline(in, line);
        chk(line.find("auto:turn:s:") != std::string::npos && line.find("an answer") != std::string::npos, "spool line");
        std::remove(spool.c_str());
    }

    // ---- helpers ----
    {
        chk(trivial_prompt("ok!") && trivial_prompt("/help") && trivial_prompt("Thank you.") && !trivial_prompt("ok, now fix the bug"),
            "trivial prompts");
        chk(trivial_prompt("/effort high") && trivial_prompt("/resume last") && trivial_prompt("continue") && trivial_prompt("ok"),
            "a slash command is trivial");
        chk(!trivial_prompt("/home/someone/projects/x full audit") && !trivial_prompt("/tmp/x.log crashed, why?") &&
                !trivial_prompt("/var/log/syslog has errors since boot"),
            "a prompt that starts with a path is a question");
        Session s("x");
        Message u;
        u.role = "user";
        u.content = "please port the whole payload tape to the c++ harness";
        s.append(u);
        u.content = "weiter";
        s.append(u);
        chk(anchored_query(s.items(), 1) == "please port the whole payload tape to the c++ harness\nweiter",
            "a short follow-up is anchored on the last real question");
    }

    // ---- the server's window is the ceiling ----
    {   // what the server counted and what it holds, from each wording of its refusal
        long p = -1, w = -1;
        chk(parse_overflow("HTTP 400: request exceeds the context window: prompt (61447 tokens) leaves no room to "
                           "answer in the context (61337); requests are never truncated", &p, &w) &&
                p == 61447 && w == 61337,
            "strata: no room to answer");
        chk(parse_overflow("request exceeds the context window: prompt (1024 tokens) + max tokens (131072) exceeds "
                           "the context (131072); requests are never truncated", &p, &w) &&
                p == 1024 && w == 131072,
            "strata: prompt plus max tokens");
        chk(parse_overflow("HTTP 400: request (65547 tokens) exceeds the available context size (65536 tokens), try "
                           "increasing it", &p, &w) &&
                p == 65547 && w == 65536,
            "llama-server");
        chk(parse_overflow("This model's maximum context length is 8192 tokens.", &p, &w) && p == 0 && w == 0,
            "a wording without the counts is still the context");
        chk(parse_overflow("HTTP 400: the prompt needs 61447 positions: the K/V pool holds 65536 positions in all "
                           "and the other slots take 8192 of them (--ctx sizes the pool; there is no host tier yet)",
                           &p, &w) &&
                    p == 61447 && w == 65536 - 8192,
            "limbo: the cache-limit refusal is the window");
        chk(parse_overflow("HTTP 400: the prompt needs 70000 positions and leaves none to answer in: the K/V pool "
                           "holds 65536 positions in all and the other slots take 0 of them", &p, &w) &&
                    p == 70000 && w == 65536,
            "limbo: nothing left to answer in");
        chk(!parse_overflow("HTTP 400: invalid tool arguments", &p, &w), "another 400 is not the window");
        chk(!parse_overflow("curl: Timeout was reached", &p, &w), "a transport error is not the window");
    }

    {   // a fast layer past the server's window is cut to it: the hard mark never sits where the server refuses
        tools::ToolRegistry reg;
        add_tool(reg, "read_file", "", true);
        ToolDeck deck(reg, tools::ToolSearchConfig::from_raw(core::json_obj({{"enabled", jsp(core::json_str("off"))}})));
        deck.arrange({"read_file"});
        Endpoint ep("http://203.0.113.1/v1");
        agent::HttpLLM llm;
        EngineConfig cfg;
        cfg.fast_layer_tokens = 65536;
        cfg.low = 0.7, cfg.high = 0.88, cfg.hard = 0.95;
        cfg.render.context_length = 61337;
        TapeEngine eng(cfg, "sys", ep, std::make_shared<Maze>(""), nullptr, deck, llm,
                       tmp_dir("spill"));
        const long layer = 61337 - 61337 / 16;
        const TapeStats st = eng.stats();
        chk(st.fast_layer == layer, "the fast layer stops a sixteenth under the window (" + std::to_string(st.fast_layer) + ")");
        chk(st.rebase_at == static_cast<long>(static_cast<double>(layer) * cfg.hard) && st.rebase_at < 61337 - 3000,
            "the hard mark leaves the reply its room (" + std::to_string(st.rebase_at) + ")");
        chk(st.high_at < st.rebase_at, "prewarm starts before the rebase");

        EngineConfig big = cfg;   // a window the layer fits in is left alone
        big.render.context_length = 262144;
        TapeEngine roomy(big, "sys", ep, std::make_shared<Maze>(""), nullptr, deck, llm,
                         tmp_dir("spill"));
        chk(roomy.stats().fast_layer == 65536, "a window above the layer changes nothing");
    }

    {   // fast layer against a live pool: the reservation is the sidekick's actual holding, not a flat half
        tools::ToolRegistry reg;
        add_tool(reg, "read_file", "", true);
        ToolDeck deck(reg, tools::ToolSearchConfig::from_raw(core::json_obj({{"enabled", jsp(core::json_str("off"))}})));
        deck.arrange({"read_file"});
        agent::HttpLLM llm;
        EngineConfig cfg;
        cfg.fast_layer_tokens = 0;   // follow the server
        cfg.low = 0.7, cfg.high = 0.88, cfg.hard = 0.95;
        // fake limbo: window 142,000, pool 144,128; main is slot 1 (57,484 held), the sidekick is slot 0,
        // another client holds slot 3 — probe() clamps main to a real slot id
        auto setup = [](Endpoint& ep, long side_tokens, long other_tokens) {
            ep.http_get = [side_tokens, other_tokens](const std::string& url, long) {
                net::Response r;
                r.status = 200;
                if (url == "http://127.0.0.1:9/props")
                    r.body = "{\"default_generation_settings\":{\"n_ctx\":142000},\"total_slots\":7,\"build_info\":\"limbo-test\","
                             "\"pool\":{\"positions\":144128,\"free_positions\":90000,\"used_pages\":8,\"shared_pages\":0,\"page\":256,\"copies\":0}}";
                else if (url == "http://127.0.0.1:9/slots")
                    r.body = "[{\"id\":0,\"n_prompt_tokens\":" + std::to_string(side_tokens) + "},"
                             "{\"id\":1,\"n_prompt_tokens\":57484},"
                             "{\"id\":3,\"n_prompt_tokens\":" + std::to_string(other_tokens) + "}]";
                else r.body = "{}";
                return r;
            };
            ep.probe();
        };
        {   // empty sidekick, no other clients: the whole window, minus the reply reserve
            Endpoint ep("http://127.0.0.1:9/v1");
            setup(ep, 0, 0);
            TapeEngine eng(cfg, "sys", ep, std::make_shared<Maze>(""), nullptr, deck, llm, tmp_dir("spill"));
            const TapeStats st = eng.stats();
            chk(st.fast_layer == 133125, "pool scale: an empty sidekick leaves the window to the tape (" + std::to_string(st.fast_layer) + ")");
            chk(st.rebase_at == 126468, "pool scale: the hard mark follows the window (" + std::to_string(st.rebase_at) + ")");
        }
        {   // the sidekick holds 20k: that is what is reserved, the rest is the tape's
            Endpoint ep("http://127.0.0.1:9/v1");
            setup(ep, 20000, 0);
            TapeEngine eng(cfg, "sys", ep, std::make_shared<Maze>(""), nullptr, deck, llm, tmp_dir("spill"));
            chk(eng.stats().fast_layer == 124128, "pool scale: the sidekick's actual holding is reserved");
        }
        {   // another client holds 30k: it pays its own rent
            Endpoint ep("http://127.0.0.1:9/v1");
            setup(ep, 0, 30000);
            TapeEngine eng(cfg, "sys", ep, std::make_shared<Maze>(""), nullptr, deck, llm, tmp_dir("spill"));
            chk(eng.stats().fast_layer == 114128, "pool scale: other clients' slots are subtracted");
        }
    }

    {   // results are counted at the ratio the server measured: a round that fits as chars/4 can still not fit
        tools::ToolRegistry reg;
        add_tool(reg, "read_file", "", true);
        ToolDeck deck(reg, tools::ToolSearchConfig::from_raw(core::json_obj({{"enabled", jsp(core::json_str("off"))}})));
        deck.arrange({"read_file"});
        Endpoint ep("http://203.0.113.1/v1");
        agent::HttpLLM llm;
        EngineConfig cfg;
        cfg.fast_layer_tokens = 10000;   // hard 9000
        cfg.hard = 0.9;
        cfg.protect_last_n = 2;
        cfg.turn_recall = false;
        cfg.prewarm = false;
        TapeEngine eng(cfg, "sys", ep, std::make_shared<Maze>(""), nullptr, deck, llm,
                       tmp_dir("spill"));
        std::vector<std::string> notes;
        eng.on_note = [&](const std::string& s) { notes.push_back(s); };
        eng.begin_turn(std::string(6000, 'q'));   // ~1.6k tokens as chars/4
        eng.payload();
        agent::CallStats st;
        st.prompt_tokens = 3200;   // the server counted twice the estimate
        eng.on_call(st);
        eng.on_assistant(assistant_calls(1, "read_file", "/a", ""));
        eng.on_tool_results({tool_result(1, std::string(14000, 'r'))});   // 3.5k by chars/4: 6.7k < 9k; 10.2k at 2x
        eng.after_tools();
        bool tried = false;   // made room or not, the engine saw the hard mark crossed
        for (const auto& n : notes) tried = tried || n.rfind("⟲ rebase", 0) == 0;
        chk(tried, "a result counted at the measured ratio crosses the hard mark");
    }

    {   // the server refused the window: its count replaces the estimate and the history is rebuilt
        tools::ToolRegistry reg;
        add_tool(reg, "read_file", "", true);
        ToolDeck deck(reg, tools::ToolSearchConfig::from_raw(core::json_obj({{"enabled", jsp(core::json_str("off"))}})));
        deck.arrange({"read_file"});
        Endpoint ep("http://203.0.113.1/v1");
        agent::HttpLLM llm;
        EngineConfig cfg;
        cfg.fast_layer_tokens = 65536;   // the config's window, bigger than the server's
        cfg.hard = 0.95;
        cfg.protect_last_n = 2;
        cfg.turn_recall = false;
        cfg.prewarm = false;
        cfg.render.context_length = 61337;
        TapeEngine eng(cfg, "sys", ep, std::make_shared<Maze>(""), nullptr, deck, llm,
                       tmp_dir("spill"));
        std::vector<std::string> notes;
        eng.on_note = [&](const std::string& s) { notes.push_back(s); };
        eng.begin_turn("read the files and tell me what is in them, one line each please");
        eng.payload();
        for (int i = 1; i <= 6; ++i) {
            eng.on_assistant(assistant_calls(i, "read_file", "/f" + std::to_string(i), ""));
            eng.on_tool_results({tool_result(i, std::string(24000, 'f'))});   // 6k tokens each as chars/4
            eng.after_tools();
            eng.payload();
            agent::CallStats st;
            st.prompt_tokens = 8000 * i;   // 48k after the sixth: under the mark, the engine sees nothing to do
            eng.on_call(st);
        }
        chk(eng.session().generation() == 0, "under the clamped mark nothing rebased yet");
        const bool again = eng.on_overflow("HTTP 400: request exceeds the context window: prompt (61447 tokens) leaves "
                                           "no room to answer in the context (61337); requests are never truncated");
        chk(again && eng.session().generation() == 1, "a refusal rebuilds the history and says to send again");
        chk(eng.stats().tokens == 0, "the old count is gone with the old epoch");
        bool said = false;
        for (const auto& n : notes) said = said || n.find("refused 61,447 tokens for a window of 61,337") != std::string::npos;
        chk(said, "the refusal is announced with the server's numbers");
        chk(!eng.on_overflow("HTTP 400: invalid tool arguments"), "another error is left to the caller");
    }


    // ---- the router in the engine: a note on the question, a note after a batch, only ever appended ----
    {
        namespace fs = std::filesystem;
        const fs::path dir = fs::path(tmp_dir("skills"));
        fs::remove_all(dir);
        auto skill = [&](const std::string& name, const std::string& desc, const std::string& tags) {
            fs::create_directories(dir / name);
            std::ofstream(dir / name / "SKILL.md") << "---\nname: " << name << "\ndescription: " << desc << "\ntags: [" << tags << "]\n---\n\nbody of " << name << "\n";
        };
        skill("podman-deep-dive", "Debug podman networking, storage and symlink mess in containers", "podman, containers, symlink");
        skill("git-branch-workflow", "Branch, rebase and merge safely; short commits", "git, branch, rebase");
        auto cat = std::make_shared<know::SkillCatalogue>(std::vector<std::shared_ptr<know::SkillSource>>{std::make_shared<know::DiskSkills>(std::vector<fs::path>{dir})});
        cat->refresh();
        know::Policy pol;
        pol.skills = know::Confidence{2, 0.5, 0.05, 0.99, 0};   // a two-card catalogue: the rule's shape, not the calibrated numbers
        pol.auto_open = false;
        know::Router router({cat, nullptr, nullptr}, pol, nullptr);

        tools::ToolRegistry reg;
        add_tool(reg, "read_file", "", true);
        ToolDeck deck(reg, tools::ToolSearchConfig::from_raw(core::json_obj({{"enabled", jsp(core::json_str("off"))}})));
        deck.arrange({"read_file"});
        Endpoint ep("http://203.0.113.1/v1");
        agent::HttpLLM llm;
        EngineConfig cfg;
        cfg.prewarm = false;
        TapeEngine eng(cfg, "sys", ep, std::make_shared<Maze>(""), nullptr, deck, llm, tmp_dir("spill_r"), &router);
        std::vector<std::string> notes;
        eng.on_note = [&](const std::string& n) { notes.push_back(n); };

        eng.begin_turn("the podman symlink container mess needs to stop");
        const auto p1 = eng.payload();
        const Message& question = p1.back();
        chk(question.role == "user" && question.content.find("needs to stop") != std::string::npos &&
                question.content.find("<retrieval why=\"turn\">") != std::string::npos && question.content.find("podman-deep-dive") != std::string::npos,
            "router/engine: the question carries the pointers, rendered once");
        chk(eng.stats().skills == 2, "router/engine: the tape stats count the catalogue");

        // a tool batch that moves the task to git
        Message a;
        a.role = "assistant";
        core::ToolCall c;
        c.id = "call_1";
        c.name = "run_terminal";
        c.arguments = "{\"cmd\":\"git rebase main\",\"intent\":\"Rebasing the branch before the merge\"}";
        a.tool_calls.push_back(c);
        eng.on_assistant(a);
        Message r;
        r.role = "tool";
        r.tool_call_id = "call_1";
        r.content = "{\"cmd\":\"git rebase main\",\"exit\":0,\"stdout\":\"ok\"}";
        eng.on_tool_results({r});
        eng.after_tools();
        const auto p2 = eng.payload();
        chk(is_prefix(wire(p1), wire(p2)), "router/engine: the request before a note is an exact prefix of the one after: the tape only grows");
        chk(p2.size() == p1.size() + 3, "router/engine: assistant call, tool result, and one note");
        const Message& note = p2.back();
        chk(note.role == "user" && note.content.find("<retrieval why=\"shift") != std::string::npos && note.content.find("git-branch-workflow") != std::string::npos,
            "router/engine: a hidden note after the results names the skill the task moved to");
        chk(eng.session().items().back()->note && eng.session().items().back()->hidden, "router/engine: the note is a hidden item, flagged as a note");
        chk(eng.session().current_user() == 0, "router/engine: a note is not a user turn: the question stays current");
        bool announced = false;
        for (const auto& n : notes) announced = announced || n.find("◈") != std::string::npos;
        chk(announced, "router/engine: the operator sees that something was said");

        // the next round on the same topic, a different call: nothing to add
        Message a2 = a;
        a2.tool_calls[0].id = "call_2";
        a2.tool_calls[0].arguments = "{\"cmd\":\"git rebase --continue\",\"intent\":\"Rebasing the branch before the merge\"}";
        Message r2 = r;
        r2.tool_call_id = "call_2";
        eng.on_assistant(a2);
        eng.on_tool_results({r2});
        eng.after_tools();
        const auto p2b = eng.payload();
        chk(p2b.size() == p2.size() + 2, "router/engine: the same topic again, another call: no second note");

        // the very same call again: poking, not working: a redirect notice
        Message a3 = a2;
        a3.tool_calls[0].id = "call_3";
        Message r3 = r2;
        r3.tool_call_id = "call_3";
        eng.on_assistant(a3);
        eng.on_tool_results({r3});
        eng.after_tools();
        const auto p2c = eng.payload();
        chk(p2c.size() == p2b.size() + 3 && p2c.back().content.find("<system-notice reason=\"repeated_call\">") != std::string::npos,
            "router/engine: the same call twice in a row gets the redirect notice");

        // a trivial turn looks nothing up
        eng.begin_turn("ok");
        const auto p3 = eng.payload();
        chk(p3.back().content == "ok", "router/engine: ok is just ok");
        fs::remove_all(dir);
    }

    // ---- a retrieval note goes with the batch it follows when that batch ages out ----
    {
        RenderPolicy pol;
        pol.tool_group_ttl = 1;
        pol.window_turns = -1;
        Renderer rd(pol, [] { return true; }, nullptr, nullptr);
        std::vector<ItemPtr> items;
        auto add = [&](Message m, bool note = false) {
            auto it = std::make_shared<Item>();
            it->msg = std::move(m);
            it->hidden = note;
            it->note = note;
            items.push_back(it);
        };
        Message q;
        q.role = "user";
        q.content = "question";
        add(q);
        add(assistant_calls(1, "read_file", "/a", ""));
        add(tool_result(1, "first result"));
        Message n1;
        n1.role = "user";
        n1.content = "<retrieval why=\"shift: x\">OLD NOTE</retrieval>";
        add(n1, true);
        add(assistant_calls(2, "read_file", "/b", ""));
        add(tool_result(2, "second result"));
        Message n2 = n1;
        n2.content = "<retrieval why=\"shift: y\">NEW NOTE</retrieval>";
        add(n2, true);
        const auto ep2 = rd.epoch(items, 0, "");
        std::string all;
        for (const auto& m : ep2.rendered) all += m.content + "\n";
        chk(all.find("[aged out of context]") != std::string::npos && all.find("first result") == std::string::npos, "aged notes: the older batch collapsed");
        chk(all.find("OLD NOTE") == std::string::npos, "aged notes: its note left with it");
        chk(all.find("NEW NOTE") != std::string::npos && all.find("second result") != std::string::npos, "aged notes: the newest batch keeps its note");
    }


    // ---- a base URL is read by its host, not by a substring ----
    {
        const auto K = [](const char* u) { return classify_host(u); };
        chk(K("http://127.0.0.1:8080/v1") == HostKind::Loopback && K("http://127.9.8.7/v1") == HostKind::Loopback &&
                K("http://localhost:8080") == HostKind::Loopback && K("http://[::1]:8080/v1") == HostKind::Loopback &&
                K("http://me@127.0.0.1/v1") == HostKind::Loopback && K("HTTP://LOCALHOST/v1") == HostKind::Loopback,
            "endpoint: loopback hosts");
        chk(K("http://192.168.1.50:8080/v1") == HostKind::Private && K("http://10.1.2.3/v1") == HostKind::Private &&
                K("http://172.16.0.1/v1") == HostKind::Private && K("http://172.31.255.254/v1") == HostKind::Private &&
                K("http://169.254.7.7/v1") == HostKind::Private && K("http://[fd00::1]:8080/v1") == HostKind::Private &&
                K("http://[fc00::2]/v1") == HostKind::Private && K("http://box.local:8080/v1") == HostKind::Private,
            "endpoint: private hosts");
        chk(K("http://203.0.113.1/v1") == HostKind::Remote && K("http://172.32.0.1/v1") == HostKind::Remote &&
                K("http://172.15.0.1/v1") == HostKind::Remote && K("http://8.8.8.8/v1") == HostKind::Remote &&
                K("https://api.example.invalid/v1") == HostKind::Remote && K("http://100.64.1.1/v1") == HostKind::Remote &&
                K("http://x.example/127.0.0.1") == HostKind::Remote && K("http://127.0.0.1.evil.example/v1") == HostKind::Remote &&
                K("http://127.0.0.1@evil.example/v1") == HostKind::Remote && K("http://localhost.evil.example/v1") == HostKind::Remote &&
                K("http://x.example/?next=localhost") == HostKind::Remote && K("") == HostKind::Remote,
            "endpoint: everything else, names and tricks included, is remote");

        const std::string props = "{\"default_generation_settings\":{\"n_ctx\":65536},\"total_slots\":2,\"build_info\":\"b1234\"}";
        std::vector<std::string> asked;
        auto fake = [&](const std::string& url, long) {
            asked.push_back(url);
            net::Response r;
            r.status = 200;
            if (url == "http://192.168.1.50:8080/props") r.body = props;
            else if (url == "http://192.168.1.50:8080/slots") r.body = "[{\"id\":0},{\"id\":1}]";
            else r.body = "<html>not a llama-server</html>";
            return r;
        };
        {   // a LAN box that answers like llama-server is one; before it answers it is not
            Endpoint lan("http://192.168.1.50:8080/v1");
            lan.http_get = fake;
            Json b0 = core::json_obj();
            lan.shape(b0, 1, false);
            chk(!lan.info().local && lan.root().empty() && !core::json_get(b0, "n_cache_reuse"), "endpoint: a private host is remote until it answers");
            lan.probe();
            Json b1 = core::json_obj();
            lan.shape(b1, 1, false);
            chk(lan.info().local && lan.root() == "http://192.168.1.50:8080" && lan.info().n_ctx == 65536 && lan.info().slots == 2 &&
                    lan.multi_slot() && core::json_get(b1, "n_cache_reuse") && core::json_get(b1, "id_slot") &&
                    !core::json_get(b1, "chat_template_kwargs"),
                "endpoint: a private host that answers like llama-server gets slots and shaping");
            // preserve_thinking=false emits chat_template_kwargs.preserve_thinking=false on local servers
            lan.preserve_thinking = false;
            Json b2 = core::json_obj();
            lan.shape(b2, 1, true);
            const Json* kw2 = core::json_get(b2, "chat_template_kwargs");
            const Json* pt2 = kw2 ? core::json_get(*kw2, "preserve_thinking") : nullptr;
            chk(pt2 && pt2->type == Json::Bool && !pt2->b,
                "endpoint: preserve_thinking=false sets chat_template_kwargs.preserve_thinking=false");
            // merges with existing chat_template_kwargs without clobbering sibling keys or explicit override
            Json b3 = core::json_obj();
            Json existing = core::json_obj();
            core::obj_set(existing, "enable_thinking", core::json_bool(true));
            core::obj_set(b3, "chat_template_kwargs", existing);
            lan.shape(b3, 1, true);
            const Json* kw3 = core::json_get(b3, "chat_template_kwargs");
            chk(kw3 && core::json_get(*kw3, "enable_thinking") && core::json_get(*kw3, "enable_thinking")->b &&
                    core::json_get(*kw3, "preserve_thinking") && !core::json_get(*kw3, "preserve_thinking")->b,
                "endpoint: preserve_thinking=false merges into existing chat_template_kwargs");
            Json b4 = core::json_obj();
            Json override_kw = core::json_obj();
            core::obj_set(override_kw, "preserve_thinking", core::json_bool(true));
            core::obj_set(b4, "chat_template_kwargs", override_kw);
            lan.shape(b4, 1, true);
            const Json* kw4 = core::json_get(b4, "chat_template_kwargs");
            chk(kw4 && core::json_get(*kw4, "preserve_thinking") && core::json_get(*kw4, "preserve_thinking")->b,
                "endpoint: explicit chat_template_kwargs.preserve_thinking in model.extra wins");
        }
        {   // a LAN box that is something else stays an API
            asked.clear();
            Endpoint other("http://192.168.1.60/v1");
            other.http_get = fake;
            other.probe();
            chk(!other.info().local && other.root().empty() && asked.size() == 1, "endpoint: a private host that is not llama-server stays remote");
            asked.clear();
            Endpoint json_only("http://192.168.1.50:8080/v1");
            json_only.http_get = [&](const std::string&, long) {
                net::Response r;
                r.status = 200;
                r.body = "{\"ok\":true}";
                return r;
            };
            json_only.probe();
            chk(!json_only.info().local, "endpoint: JSON that is not /props does not make it a llama-server");
        }
        {   // a remote provider is never probed; loopback always is
            asked.clear();
            Endpoint far("http://203.0.113.1/v1");
            far.http_get = fake;
            far.probe();
            chk(asked.empty() && !far.info().local && far.root().empty(), "endpoint: a remote host gets no probes");
            Endpoint trick("http://x.example/127.0.0.1");
            trick.http_get = fake;
            trick.probe();
            chk(asked.empty() && !trick.info().local, "endpoint: a loopback address in the path is not loopback");
            Endpoint lo("http://127.0.0.1:1/v1");
            lo.http_get = fake;
            chk(lo.info().local && lo.root() == "http://127.0.0.1:1", "endpoint: loopback is local at once");
            lo.probe();
            chk(!asked.empty() && asked[0] == "http://127.0.0.1:1/props", "endpoint: loopback is probed");
        }
        {   // limbo's /props: the vision field and the live pool. The watermarks scale from these,
            // and pool_tokens resolves the sidekick from the probe's own reading of /slots.
            const std::string lprops =
                "{\"default_generation_settings\":{\"n_ctx\":131077},\"total_slots\":2,\"build_info\":\"limbo-test\","
                "\"vision\":false,\"pool\":{\"positions\":131072,\"free_positions\":90000,\"used_pages\":8,"
                "\"shared_pages\":0,\"page\":256,\"copies\":0}}";
            Endpoint limbo("http://127.0.0.1:9/v1");
            limbo.http_get = [&](const std::string& url, long) {
                net::Response r;
                r.status = 200;
                if (url == "http://127.0.0.1:9/props") r.body = lprops;
                else if (url == "http://127.0.0.1:9/slots") r.body = "[{\"id\":0,\"n_prompt_tokens\":1000},{\"id\":1,\"n_prompt_tokens\":2000}]";
                else r.body = "{}";
                return r;
            };
            limbo.probe();
            chk(limbo.info().vision_known && !limbo.info().vision, "endpoint: a server that answers the vision field is read — vision off");
            const Endpoint::PoolSnapshot& snap = limbo.pool_snapshot();
            chk(snap.live && snap.positions == 131072 && snap.free == 90000 && snap.slots.size() == 2,
                "endpoint: the probe keeps the pool's numbers and every slot's share from one reading");
            // main_ clamps to slots-1 = 1 at the probe; the sidekick is 0, which held 1000.
            chk(limbo.pool_tokens(500) == 1500, "endpoint: pool_tokens counts main plus the sidekick the probe saw");
            limbo.promote(0);
            chk(limbo.pool_tokens(500) == 2500, "endpoint: after a promotion the sidekick resolves to the other slot's share");
        }
        {   // a server without the fields: vision stays unknown (the server's own policy decides), the pool stays dead
            Endpoint plain("http://127.0.0.1:8/v1");
            plain.http_get = [&](const std::string& url, long) {
                net::Response r;
                r.status = 200;
                if (url == "http://127.0.0.1:8/props") r.body = "{\"default_generation_settings\":{\"n_ctx\":8192},\"total_slots\":2,\"build_info\":\"llama\"}";
                else if (url == "http://127.0.0.1:8/slots") r.body = "[{\"id\":0,\"n_prompt_tokens\":7},{\"id\":1,\"n_prompt_tokens\":0}]";
                else r.body = "{}";
                return r;
            };
            plain.probe();
            chk(!plain.info().vision_known && !plain.pool_snapshot().live, "endpoint: no vision field, no pool — both stay unknown and dead");
            chk(plain.pool_tokens(100) == 107, "endpoint: without a live pool, pool_tokens still reads /slots for the sidekick");
        }
    }

    // ---- the pool drives the watermarks: the fast layer is what this client actually holds — the window
    // minus the reply reserve, minus other clients' slots, minus what the sidekick actually holds ----
    {
        auto run = [](int n_slots, long stranger_tokens) {
            tools::ToolRegistry reg;
            add_tool(reg, "read_file", "", true);
            ToolDeck deck(reg, tools::ToolSearchConfig::from_raw(core::json_obj({{"enabled", jsp(core::json_str("off"))}})));
            deck.arrange({"read_file"});
            Endpoint limbo("http://127.0.0.1:9/v1");
            limbo.http_get = [n_slots, stranger_tokens](const std::string& url, long) {
                net::Response r;
                r.status = 200;
                if (url.find("/props") != std::string::npos)
                    r.body = "{\"default_generation_settings\":{\"n_ctx\":131077},\"total_slots\":" + std::to_string(n_slots) +
                             ",\"build_info\":\"limbo-test\",\"vision\":false,"
                             "\"pool\":{\"positions\":131072,\"free_positions\":65536,\"used_pages\":8,\"shared_pages\":0,\"page\":256,\"copies\":0}}";
                else if (url.find("/slots") != std::string::npos) {
                    // main clamps to slots-1 = 1 and the sidekick is 0: ids 0 and 1 are this client's,
                    // the higher ones belong to other clients
                    std::string b = "[";
                    for (int id = 0; id < n_slots; ++id) {
                        if (id) b += ",";
                        const long held = id < 2 ? 0 : stranger_tokens;
                        b += "{\"id\":" + std::to_string(id) + ",\"n_prompt_tokens\":" + std::to_string(held) + "}";
                    }
                    r.body = b + "]";
                } else r.body = "{}";
                return r;
            };
            agent::HttpLLM llm;
            EngineConfig cfg;
            cfg.fast_layer_tokens = 0;   // follow the live window and pool
            cfg.turn_recall = false;
            cfg.prewarm = false;
            TapeEngine eng(cfg, "sys", limbo, std::make_shared<Maze>(""), nullptr, deck, llm, tmp_dir("spill_pool"));
            eng.begin_turn("q");   // the turn's watermark tick repolls the server and measures the pool
            return eng.stats().fast_layer;
        };
        // both slots are this client's and the sidekick is empty: nothing to reserve → the whole window
        // minus the reply reserve binds, not half of anything
        chk(run(2, 0) == 131077 - 131077 / 16, "the fast layer is the whole window minus the reserve when the sidekick holds nothing");
        // two stranger slots hold 50k of the 131072 → the layer is what is left of the pool
        chk(run(4, 25000) == 131072 - 50000,
            "the fast layer is the pool minus what the other clients' slots hold");
    }

    // ---- watermark reclaim: under pressure, idle slots that are not this session's main -- residue from
    // finished sub-agents and dead sessions -- are erased so the unified KV's freed positions reach the fast
    // layer instead of being counted as `others` forever. An idle pool erases no one. ----
    {
        auto run = [](long pressure, const std::string& dir, std::vector<long>* slots_after) {
            // 4 slots: main clamps to 1 and the sidekick is 0 (this client's); slot 2 holds 30k of residue
            // from a finished sub-agent, slot 3 is empty. Erase POSTs clear the slot, so the post-reclaim
            // probe sees the freed positions.
            std::vector<long> slot_tokens = {0, 0, 30000, 0};
            std::vector<int> erased;
            tools::ToolRegistry reg;
            add_tool(reg, "read_file", "", true);
            ToolDeck deck(reg, tools::ToolSearchConfig::from_raw(core::json_obj({{"enabled", jsp(core::json_str("off"))}})));
            deck.arrange({"read_file"});
            Endpoint limbo("http://127.0.0.1:9/v1");
            limbo.http_get = [&](const std::string& url, long) {
                net::Response r;
                r.status = 200;
                if (url.find("/props") != std::string::npos)
                    r.body = "{\"default_generation_settings\":{\"n_ctx\":131077},\"total_slots\":4,"
                             "\"build_info\":\"limbo-test\",\"vision\":false,"
                             "\"pool\":{\"positions\":131072,\"free_positions\":65536,\"used_pages\":8,"
                             "\"shared_pages\":0,\"page\":256,\"copies\":0}}";
                else if (url.find("/slots") != std::string::npos) {
                    std::string b = "[";
                    for (int id = 0; id < 4; ++id) {
                        if (id) b += ",";
                        b += "{\"id\":" + std::to_string(id) + ",\"n_prompt_tokens\":" +
                             std::to_string(slot_tokens[id]) + ",\"is_processing\":false}";
                    }
                    r.body = b + "]";
                }
                else r.body = "{}";
                return r;
            };
            limbo.http_post = [&](const std::string& url, const std::string&, long) {
                net::Response r;
                r.status = 200;
                const auto pos = url.find("/slots/");
                if (pos != std::string::npos) {
                    const int id = std::atoi(url.c_str() + pos + 7);   // "/slots/" is 7 chars
                    erased.push_back(id);
                    if (id >= 0 && id < 4) slot_tokens[id] = 0;
                }
                r.body = "{\"success\":true}";
                return r;
            };
            agent::HttpLLM llm;
            EngineConfig cfg;
            cfg.fast_layer_tokens = 0;   // follow the live window and pool
            cfg.turn_recall = false;
            cfg.prewarm = false;
            TapeEngine eng(cfg, "sys", limbo, std::make_shared<Maze>(""), nullptr, deck, llm, tmp_dir(dir));
            if (pressure > 0) {
                agent::CallStats st;
                st.prompt_tokens = pressure;   // the server counted this much onto the tape
                eng.on_call(st);
            }
            eng.begin_turn("q");   // the turn's watermark tick repolls the server and measures the pool
            if (slots_after) *slots_after = slot_tokens;
            return erased;
        };
        const auto has = [](const std::vector<int>& v, int x) {
            for (int id : v) if (id == x) return true;
            return false;
        };
        // An idle pool is not pressure: another client's residue is left alone.
        chk(run(0, "spill_reclaim_idle", nullptr).empty(), "watermark reclaim: an idle pool erases no one's slot");
        // 120k counted against a fast layer pinned near 50k by the residue is pressure: the residue is
        // reclaimed and this session's main is never touched.
        std::vector<long> after;
        const std::vector<int> erased = run(120000, "spill_reclaim_busy", &after);
        chk(has(erased, 2), "watermark reclaim: the idle residue slot was erased under pressure");
        chk(!has(erased, 1), "watermark reclaim: this session's main slot was never erased");
        chk(after[2] == 0, "watermark reclaim: the freed position is visible to the post-reclaim probe");
    }

    // ---- stats() from any thread while the worker drives a turn ----
    {
        tools::ToolRegistry reg;
        add_tool(reg, "read_file", "", true);
        ToolDeck deck(reg, tools::ToolSearchConfig::from_raw(core::json_obj({{"enabled", jsp(core::json_str("off"))}})));
        deck.arrange({"read_file"});
        Endpoint ep("http://203.0.113.1/v1");
        agent::HttpLLM llm;
        EngineConfig cfg;
        cfg.turn_recall = false;
        cfg.prewarm = false;
        TapeEngine eng(cfg, "you are a test", ep, std::make_shared<Maze>(""), nullptr, deck, llm, tmp_dir("spill_stats"));
        chk(eng.stats().history == 0 && eng.stats().session == eng.session().id(), "stats: a snapshot exists from the constructor on");
        std::atomic<bool> stop{false};
        std::atomic<long> reads{0}, bad{0};
        std::thread reader([&] {
            int epoch = 0;
            size_t history = 0;
            while (!stop.load(std::memory_order_acquire)) {
                const TapeStats st = eng.stats();
                if (st.epoch < epoch || st.history < history || st.history > 1000 || st.session.empty()) bad.fetch_add(1);
                epoch = st.epoch, history = st.history;
                reads.fetch_add(1);
            }
        });
        int n = 0;
        for (int turn = 0; turn < 6; ++turn) {
            eng.begin_turn("turn " + std::to_string(turn) + ": read the files and report");
            for (int k = 0; k < 4; ++k) {
                (void)eng.payload();
                ++n;
                eng.on_assistant(assistant_calls(n, "read_file", "/f" + std::to_string(n), std::string(200, 'r')));
                eng.on_tool_results({tool_result(n, std::string(300, 'x'))});
                eng.after_tools();
            }
            Message fin;
            fin.role = "assistant";
            fin.content = "done";
            eng.on_assistant(fin);
            eng.end_turn(fin.content, false);
        }
        stop.store(true, std::memory_order_release);
        reader.join();
        chk(bad.load() == 0 && reads.load() > 0, "stats: a reader on another thread only ever sees whole, forward-moving snapshots (" +
                                                  std::to_string(reads.load()) + " reads)");
        chk(eng.stats().history == eng.session().items().size(), "stats: after the turn the snapshot is the current state");
        eng.sync();
        chk(eng.stats().session == eng.session().id(), "stats: sync republishes");
    }

    // ---- end_turn closes a turn once ----
    {
        struct Count : know::EventSink {
            std::atomic<int> turn_ends{0};
            void emit(know::Event&& e) noexcept override {
                if (e.type == know::Event::Type::TurnEnd) turn_ends.fetch_add(1);
            }
        };
        auto sink = std::make_shared<Count>();
        know::Router router({nullptr, nullptr, nullptr}, know::Policy{}, nullptr);
        router.set_sink(sink);
        tools::ToolRegistry reg;
        ToolDeck deck(reg, tools::ToolSearchConfig::from_raw(core::json_obj({{"enabled", jsp(core::json_str("off"))}})));
        deck.arrange({});
        Endpoint ep("http://203.0.113.1/v1");
        agent::HttpLLM llm;
        EngineConfig cfg;
        cfg.prewarm = false;
        TapeEngine eng(cfg, "sys", ep, std::make_shared<Maze>(""), nullptr, deck, llm, tmp_dir("spill_end"), &router);
        eng.end_turn("an answer", false);
        chk(sink->turn_ends.load() == 0, "end_turn: nothing to close before a turn began");
        eng.begin_turn("a question that is long enough to count as one");
        eng.end_turn("", true);   // what the agent loop does from its catch block
        eng.end_turn("", true);
        eng.end_turn("an answer", false);
        chk(sink->turn_ends.load() == 1, "end_turn: a second call for the same turn does nothing (" + std::to_string(sink->turn_ends.load()) + ")");
        eng.begin_turn("the next question, also long enough to count");
        eng.end_turn("an answer", false);
        chk(sink->turn_ends.load() == 2, "end_turn: the next turn closes again");
    }

    // ---- spill: private, bounded, gone with its session ----
    {
        namespace fs = std::filesystem;
        const std::string root = tmp_dir("spill_modes");
        {
            Spill sp(root + "/dd-1a2b3c-00ff");
            const std::string f = sp.write("read_file", "some output");
            chk(!f.empty() && mode_of(f) == 0600 && mode_of(sp.dir()) == 0700, "spill: files 0600, directory 0700");
            fs::permissions(f, fs::perms::owner_all | fs::perms::group_read | fs::perms::others_read);
            const std::string again = Spill(root + "/dd-1a2b3c-00ff").write("read_file", "second");   // a fresh counter: same name, widened by hand
            chk(mode_of(again) == 0600, "spill: an existing file is narrowed back to 0600");
            sp.remove_all();
            chk(!fs::exists(root + "/dd-1a2b3c-00ff"), "spill: remove_all takes the session's directory");
        }
        {   // a session's directory goes with the engine
            tools::ToolRegistry reg;
            ToolDeck deck(reg, tools::ToolSearchConfig::from_raw(core::json_obj({{"enabled", jsp(core::json_str("off"))}})));
            deck.arrange({});
            Endpoint ep("http://203.0.113.1/v1");
            agent::HttpLLM llm;
            EngineConfig cfg;
            std::string first_dir;
            {
                TapeEngine eng(cfg, "sys", ep, std::make_shared<Maze>(""), nullptr, deck, llm, root);
                first_dir = root + "/" + eng.session().id();
                Spill(first_dir).write("x", "y");
                chk(fs::exists(first_dir), "spill: the session wrote its directory");
                eng.reset();
                chk(!fs::exists(first_dir), "spill: reset takes the old session's directory");
                Spill(root + "/" + eng.session().id()).write("x", "y");
                first_dir = root + "/" + eng.session().id();
            }
            chk(!fs::exists(first_dir), "spill: the destructor takes the session's directory");
        }
        {   // old session directories are swept; other directories and young ones are not
            const fs::path old_s = fs::path(root) / "dd-5e5e5e-1234", young = fs::path(root) / "dd-5e5e5e-5678", other = fs::path(root) / "keepme";
            for (const auto& d : {old_s, young, other}) {
                fs::create_directories(d);
                std::ofstream(d / "f.txt") << "x";
            }
            const auto eight_days = std::chrono::hours(24 * 8);
            fs::last_write_time(old_s, fs::file_time_type::clock::now() - eight_days);
            fs::last_write_time(other, fs::file_time_type::clock::now() - eight_days);
            Spill::sweep(root);
            chk(!fs::exists(old_s) && fs::exists(young) && fs::exists(other), "spill: sweep removes only old session directories");
        }
    }

    // ---- an excerpt cut at a line number too large for a long does not throw ----
    {
        RenderPolicy pol;
        pol.context_length = 8000;   // a small window: a 5k result is over its share
        Renderer rd(pol, [] { return true; }, nullptr, nullptr);
        std::string text = "     1|" + std::string(900, 'z') + "\n" + std::string(30, '9') + "|" + std::string(900, 'z') + "\n";
        for (int i = 3; i <= 6; ++i) text += "     " + std::to_string(i) + "|" + std::string(900, 'z') + "\n";
        const std::string content = core::json_dump(core::json_obj({{"path", jsp(core::json_str("/f"))},
                                                                    {"content", jsp(core::json_str(text))},
                                                                    {"total_lines", jsp(core::json_num(6))}}));
        std::vector<ItemPtr> view;
        auto add = [&](Message m) {
            auto it = std::make_shared<Item>();
            it->msg = std::move(m);
            view.push_back(it);
        };
        add(assistant_calls(9, "read_file", "/f", ""));
        Message t = tool_result(9, content);
        add(t);
        bool threw = false;
        std::string cut;
        try {
            cut = rd.capped(t, view);
        } catch (...) {
            threw = true;
        }
        chk(!threw && cut.find(Renderer::kResultCut) != std::string::npos, "render: a 30-digit line prefix in a cut read does not throw");
    }

    // ---- prefix-cache stability with >4 images: HttpLLM::body() never mutates earlier images mid-epoch;
    //      Renderer::epoch() trims older images cleanly ONLY at epoch boundaries ----
    {
        auto make_img = [](int idx) {
            core::ImageRef ir;
            ir.digest = "deadbeef0000000" + std::to_string(idx);
            ir.mime = "image/png";
            ir.b64 = std::string(64, static_cast<char>('A' + (idx % 26)));
            return ir;
        };

        agent::HttpLLM llm;
        llm.model = "test-vlm";
        std::vector<Message> msgs;
        {
            Message sys;
            sys.role = "system";
            sys.content = "sys";
            msgs.push_back(std::move(sys));
        }
        auto push_shot = [&](int idx) {
            msgs.push_back(assistant_calls(idx, "desktop_snapshot", "", ""));
            Message t = tool_result(idx, R"({"capture_id":)" + std::to_string(idx) + "}");
            t.images.push_back(make_img(idx));
            msgs.push_back(std::move(t));
        };

        // 4 images first -> snapshot serialized messages[0..8]
        for (int i = 1; i <= 4; ++i) push_shot(i);
        const Json body4 = llm.body(msgs, core::json_arr());
        const Json* m4 = core::json_get(body4, "messages");
        chk(m4 && m4->type == Json::Arr && m4->arr.size() == 9, "image prefix: 4-shot body has 9 messages");

        // Append 5th and 6th screenshots -> earlier messages[0..8] MUST remain byte-for-byte identical!
        push_shot(5);
        push_shot(6);
        const Json body6 = llm.body(msgs, core::json_arr());
        const Json* m6 = core::json_get(body6, "messages");
        bool prefix_identical = m4 && m6 && m6->type == Json::Arr && m6->arr.size() == 13;
        for (size_t i = 0; prefix_identical && i < m4->arr.size(); ++i)
            prefix_identical = (core::json_dump(*m4->arr[i]) == core::json_dump(*m6->arr[i]));
        chk(prefix_identical, "image prefix: appending 5th/6th screenshot keeps messages[0..8] byte-identical (no mid-epoch KV reset)");

        // Epoch boundary (Renderer::epoch) enforces image_window cleanly once per epoch
        RenderPolicy pol;
        pol.image_window = 2;
        Renderer rd(pol, [] { return true; }, nullptr, nullptr);
        std::vector<ItemPtr> items;
        for (size_t i = 1; i < msgs.size(); ++i) {
            auto it = std::make_shared<Item>();
            it->msg = msgs[i];
            items.push_back(std::move(it));
        }
        auto ep = rd.epoch(items, 0, "");
        int with_img = 0, dropped_note = 0;
        for (const auto& m : ep.rendered) {
            if (!m.images.empty()) ++with_img;
            if (m.content.find("image payload dropped at epoch boundary") != std::string::npos) ++dropped_note;
        }
        chk(with_img == 2 && dropped_note == 4,
            "image epoch: Renderer::epoch keeps newest image_window (2) and drops older 4 at epoch boundary");
    }

    if (g_fail) std::printf("%d FAILED\n", g_fail);
    else std::printf("all context tests passed\n");
    return g_fail ? 1 : 0;
}
