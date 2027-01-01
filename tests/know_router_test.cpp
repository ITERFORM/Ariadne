// dd::know — when to look something up: signals, triggers, the working set, the router, the notes.
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <thread>

#include "dd/context/memory.hpp"
#include "dd/know/deliver.hpp"
#include "dd/know/memory_catalogue.hpp"
#include "dd/know/policy.hpp"
#include "dd/know/prompt.hpp"
#include "dd/know/resolver.hpp"
#include "dd/know/router.hpp"
#include "dd/know/signal.hpp"
#include "dd/know/skills.hpp"
#include "dd/know/trigger.hpp"
#include "dd/know/working_set.hpp"
#include "dd/core/logbook.hpp"

namespace fs = std::filesystem;
using namespace dd;
using namespace dd::know;

static int g_fail = 0;
static void chk(bool ok, const std::string& label) {
    if (!ok) { ++g_fail; std::printf("FAIL %s\n", label.c_str()); }
}
static bool has(const std::string& hay, const std::string& needle) { return hay.find(needle) != std::string::npos; }

// ---- a pod stand-in: curated rows, a slow recall, labels and gets ----
struct FakePod : context::Memory {
    std::vector<context::Hit> rows;
    std::atomic<bool> is_up{true};
    std::atomic<int> recalls{0}, gets{0};
    std::atomic<int> recall_ms{0}, get_ms{0}, first_recall_ms{0};   // the first recall alone can be slower
    bool echo_query = false;   // recall answers with a hit that quotes the question it was asked
    std::vector<context::Hit> recall_hits;
    std::set<long> hidden;   // ids a flaky listing leaves out
    void add(const std::string& label, const std::string& content) {
        context::Hit h;
        h.id = static_cast<long>(rows.size()) + 500;
        h.label = label;
        h.content = content;
        rows.push_back(h);
    }
    bool configured() const override { return true; }
    bool up() const override { return is_up.load(); }
    bool probe() override { return is_up.load(); }
    std::vector<context::Hit> recall(const std::string& query, int, const std::string&) override {
        const int n = ++recalls;
        if (n == 1) std::this_thread::sleep_for(std::chrono::milliseconds(first_recall_ms.load()));
        std::this_thread::sleep_for(std::chrono::milliseconds(recall_ms.load()));
        if (!echo_query) return recall_hits;
        context::Hit h;
        h.id = 1000 + n;
        h.label = "decision:topic";
        h.content = "ANSWER-FOR[" + query + "]";
        h.score = 0.9;
        return {h};
    }
    long remember(const std::string&, const std::string&) override { return -1; }
    std::vector<context::Hit> think(long, int) override { return {}; }
    std::vector<context::Hit> facts(long, int) override { return {}; }
    std::string intent(const std::string&) override { return "general"; }
    int connect(const std::vector<context::Edge>&) override { return 0; }
    std::vector<context::Hit> labels(const std::string& prefix, int offset, int limit) override {
        std::vector<context::Hit> out;
        if (!is_up) return out;
        int skip = offset;
        for (const auto& r : rows) {
            if (r.label.rfind(prefix, 0) != 0 || hidden.count(r.id)) continue;
            if (skip-- > 0) continue;
            if (static_cast<int>(out.size()) >= limit) break;
            context::Hit h;
            h.id = r.id;
            h.label = r.label;
            out.push_back(h);
        }
        return out;
    }
    std::vector<context::Hit> get(const std::vector<long>& ids) override {
        ++gets;
        std::this_thread::sleep_for(std::chrono::milliseconds(get_ms.load()));
        std::vector<context::Hit> out;
        if (!is_up) return out;
        for (long id : ids)
            for (const auto& r : rows)
                if (r.id == id) out.push_back(r);
        return out;
    }
};

static void write(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}

static std::string skill_md(const std::string& name, const std::string& desc, const std::string& tags, const std::string& body) {
    return "---\nname: " + name + "\ndescription: " + desc + "\ntags: [" + tags + "]\n---\n\n# " + name + "\n\n" + body;
}

static core::ToolCall call(const std::string& tool, const std::string& args, const std::string& id = "c1") {
    core::ToolCall c;
    c.id = id;
    c.name = tool;
    c.arguments = args;
    return c;
}

// ================= call records =================
static void test_records() {
    auto r = make_record(call("run_terminal", "{\"cmd\":\"sudo podman ps -a | grep quadlet\",\"intent\":\"Checking the quadlet units\"}"),
                         "{\"cmd\":\"podman ps\",\"exit\":0,\"stdout\":\"CONTAINER ID  IMAGE\\n\"}");
    chk(r.tool == "run_terminal" && r.intent == "Checking the quadlet units", "record: tool and intent");
    chk(r.binaries.size() == 2 && r.binaries[0] == "podman" && r.binaries[1] == "grep", "record: the programs of a pipeline, sudo skipped");
    chk(!r.failed && !r.empty, "record: a call that printed something is neither failed nor empty");
    chk(r.digest.find("intent") == std::string::npos, "record: the digest leaves the intent out");

    auto a = make_record(call("run_terminal", "{\"cmd\":\"ls /srv/x\",\"intent\":\"one\"}"), "{\"exit\":0,\"stdout\":\"\"}");
    auto b = make_record(call("run_terminal", "{\"cmd\":\"ls /srv/x\",\"intent\":\"two\"}"), "{\"exit\":0,\"stdout\":\"\"}");
    chk(a.digest == b.digest && a.exploring && a.empty, "record: same call, other intent: same digest; ls with no output is a blind look");

    auto held = make_record(call("run_terminal", "{\"cmd\":\"docker ps\"}"),
                            "{\"error\":\"[rule podman-not-docker · told once] This box runs podman.\\nThis call was not run. Call again once you have taken the rule into account.\"}");
    chk(held.refused && !held.failed && held.error.empty() && !held.exploring, "record: a call a rule held is refused: not failed, not blind, nothing to look up");
    auto f = make_record(call("run_terminal", "{\"cmd\":\"make build/ariadne\"}"),
                         "{\"cmd\":\"make\",\"exit\":2,\"stdout\":\"src/a.cpp:312: error: 'foo' was not declared\\nmake: *** [Makefile:67: x] Error 1\"}");
    chk(f.failed && f.exit == 2 && !f.error.empty(), "record: a nonzero exit fails, with an error");
    chk(f.error.find("312") == std::string::npos && f.error.find("#") != std::string::npos, "record: numbers are folded out of the signature: " + f.error);
    auto g = make_record(call("run_terminal", "{\"cmd\":\"make build/ariadne\"}"),
                         "{\"cmd\":\"make\",\"exit\":2,\"stdout\":\"src/b.cpp:77: error: 'foo' was not declared\\nmake: *** [Makefile:67: x] Error 1\"}");
    chk(f.error == g.error, "record: the same error on another line is the same signature");

    auto m = make_record(call("read_file", "{\"path\":\"/home/x/missing.cpp\"}"), "{\"error\":\"cannot open /home/x/missing.cpp\"}");
    chk(m.failed && m.exploring && m.empty && m.paths.size() == 1, "record: a read that cannot open is a blind look");
    auto d = make_record(call("list_dir", "{\"path\":\"/srv\"}"), "{\"path\":\"/srv\",\"entries\":[]}");
    chk(d.exploring && d.empty && !d.failed, "record: an empty listing found nothing");
    auto ok = make_record(call("read_file", "{\"path\":\"/srv/a.cpp\"}"), "{\"path\":\"/srv/a.cpp\",\"content\":\"int x;\"}");
    chk(!ok.exploring && !ok.empty, "record: a read that worked is progress, not exploring");
    auto mcp = make_record(call("mazemaker_recall", "{\"query\":\"x\"}"), "[{\"id\":1}]");
    chk(!mcp.failed && !mcp.empty && !mcp.exploring, "record: another tool's result is taken as it is");

    chk(error_signature("").empty(), "signature: nothing");
    chk(error_signature("all fine\nreally fine\nstill fine") == "still fine", "signature: no cue: the last line");
    chk(error_signature("ok\nerror: cannot open /a/b/c.txt:12\nok") == "error: cannot open <path>:#", "signature: " + error_signature("ok\nerror: cannot open /a/b/c.txt:12\nok"));
    chk(error_signature("make: *** [Makefile:67: build/ariadne] Error 1") == error_signature("make: *** [Makefile:12: build/dd_maze_tests] Error 2"), "signature: line numbers and build targets fold");
}

// ================= the working set =================
static void test_working_set() {
    WorkingSet ws;
    Uri skill, other;
    skill.id = "podman-deep-dive";
    other.id = "git-branch-workflow";
    ws.new_turn("q1");
    ws.offered(skill, "podman-deep-dive", 40);
    chk(ws.offered_this_turn(skill) && ws.offered_this_epoch(skill) && !ws.offered_this_turn(other), "ws: offered this turn and epoch");
    ws.new_turn("q2");
    chk(!ws.offered_this_turn(skill) && ws.offered_this_epoch(skill), "ws: a new turn may offer it again, the epoch remembers it");
    ws.new_epoch(1);
    chk(!ws.offered_this_epoch(skill), "ws: a new epoch forgets");

    ws.opened(skill, "podman-deep-dive", 900);
    chk(ws.open_in_window(skill), "ws: opened in this epoch: its text is in the window");
    ws.new_epoch(2);
    chk(!ws.open_in_window(skill), "ws: after a rebase its text is gone");
    chk(ws.in_use(Kind::Skill, 2).size() == 1 && ws.in_use(Kind::Skill, 2)[0].title == "podman-deep-dive", "ws: ... but the skill is still the one in use");
    ws.new_turn("q3");
    ws.new_turn("q4");
    chk(ws.in_use(Kind::Skill, 2).empty(), "ws: not in use any more after two turns");

    // topics
    ws.new_turn("q5");
    std::vector<Term> t = {{"podman", 1}, {"quadlet", 1}, {"systemctl", 1}};
    chk(ws.uncovered(t) == 3, "ws: nothing covered at first");
    ws.cover({{"podman", 1}});
    chk(ws.uncovered(t) == 2 && ws.covered("podman"), "ws: covered terms are not new");

    // notes
    chk(ws.rounds_since_note() > 100, "ws: no note yet this turn");
    ws.new_round();
    ws.noted();
    ws.new_round();
    chk(ws.rounds_since_note() == 1, "ws: rounds since the last note");

    // what the model has been doing
    auto rec = [](const char* tool, const char* args, bool exploring, bool empty, bool failed = false, const char* err = "") {
        CallRecord c;
        c.tool = tool;
        c.digest = std::string(tool) + "|" + args;
        c.exploring = exploring;
        c.empty = empty;
        c.failed = failed;
        c.error = err;
        return c;
    };
    ws.new_turn("q6");
    ws.record({rec("run_terminal", "a", false, false), rec("read_file", "x", false, false)});
    chk(ws.identical_streak() == 1 && ws.blind_streak() == 0, "ws: two different calls");
    ws.record({rec("read_file", "x", false, false), rec("read_file", "x", false, false)});
    chk(ws.identical_streak() == 3, "ws: the same call three times in a row");
    ws.new_turn("q7");
    ws.record({rec("list_dir", "/a", true, true), rec("run_terminal", "ls /b", true, true, true, "no such file"), rec("list_dir", "/c", true, true)});
    chk(ws.blind_streak() == 3 && ws.last_blind_summary().find("list_dir x2") != std::string::npos, "ws: three looks around that found nothing: " + ws.last_blind_summary());
    ws.record({rec("write_file", "f", false, false)});
    chk(ws.blind_streak() == 0, "ws: progress ends the streak");
    ws.record({rec("run_terminal", "b", false, true, true, "error: x #"), rec("run_terminal", "c", false, true, true, "error: x #")});
    chk(ws.failures("error: x #") == 2 && ws.family_failures("run_terminal") == 3, "ws: failures counted by signature and by tool");
    chk(!ws.was_warned("error: x #"), "ws: not spoken to yet");
    ws.warn("error: x #");
    chk(ws.was_warned("error: x #"), "ws: spoken to");
    ws.new_turn("q8");
    chk(ws.failures("error: x #") == 0 && !ws.stalled(), "ws: a new turn starts clean");
}

// ================= triggers (pure) =================
struct Fixture {
    Policy policy;
    Distiller distill;
    WorkingSet ws;
    IdfFn idf = [](const std::string&) { return 2.0f; };   // every term is known to the index
    Plan plan(const Signal& s, std::vector<std::unique_ptr<Trigger>> triggers = default_triggers()) {
        Plan out;
        const PlanContext c{ws, policy, distill, idf};
        for (const auto& t : triggers) t->plan(s, c, out);
        return out;
    }
};

static void test_triggers() {
    Fixture f;
    TurnStarted t;
    t.text = "restart the quadlet unit for the pod";
    t.anchored = t.text;
    auto p = f.plan(t);
    chk(p.size() == 1 && p[0].reason == "turn" && p[0].deep && p[0].where == Placement::QuestionNote && p[0].kinds.size() == 3, "turn: one intent, deep, on the question");
    chk(p[0].wait_ms == f.policy.deep_ms, "turn: waits the short deadline for an action");
    chk(!p[0].query.terms.empty() && p[0].query.text == t.text, "turn: a distilled query, the words as written for the deep leg");

    t.text = "what did we decide about the dream engine last time?";
    t.anchored = t.text;
    p = f.plan(t);
    chk(p.size() == 1 && p[0].wait_ms == f.policy.deep_recall_ms, "turn: a question about the past waits for the pod");
    chk(asks_about_the_past("wie war das nochmal, haben wir das beschlossen?") && !asks_about_the_past("fix the build"), "turn: past-tense cues, English and German");

    t.trivial = true;
    chk(f.plan(t).empty(), "turn: ok, thanks: nothing to look up");
    t.trivial = false;
    t.skip_deep = true;
    p = f.plan(t);
    chk(p.size() == 1 && !p[0].deep, "turn: right after a rebase the pod was just asked: pointers only");

    // shift: a topic the turn has not covered
    Fixture s;
    s.ws.new_turn("fix the tui");
    s.ws.new_round();
    CallsFinished cf;
    CallRecord c1;
    c1.tool = "run_terminal";
    c1.intent = "Checking the quadlet units";
    c1.binaries = {"systemctl", "podman"};
    c1.paths = {"/home/dev/projects/mazemaker/quadlet/db.container"};
    cf.calls = {c1};
    s.policy.shift_deep = false;
    p = s.plan(cf);
    chk(!p.empty() && p.back().reason.rfind("shift: ", 0) == 0 && p.back().where == Placement::AfterTools && !p.back().deep, "shift: new terms after a batch: a local lookup after the tools");
    s.policy.shift_deep = true;   // the default: the pod too, without a wait, the question as the anchor
    p = s.plan(cf);
    chk(!p.empty() && p.back().deep && p.back().wait_ms == 0 && has(p.back().query.text, "while working on: fix the tui"),
        "shift: by default the pod is asked too, no wait, anchored on the question");
    s.ws.cover(p.back().query.terms);
    s.ws.new_round();
    p = s.plan(cf);
    chk(p.empty(), "shift: the same topic again says nothing");

    Fixture gap;
    gap.ws.new_turn("q");
    gap.ws.new_round();
    gap.ws.noted();
    gap.ws.new_round();
    chk(gap.plan(cf).empty(), "shift: not on the heels of the last note");
    Fixture off;
    off.policy.shift = false;
    off.ws.new_turn("q");
    off.ws.new_round();
    chk(off.plan(cf).empty(), "shift: mid_turn.shift: false switches it off");
    Fixture noroute;
    noroute.policy.auto_route = false;
    noroute.ws.new_turn("q");
    noroute.ws.new_round();
    chk(noroute.plan(cf).empty(), "shift: skills.auto_route: false switches it off");

    // failure
    Fixture fl;
    fl.ws.new_turn("build it");
    fl.ws.new_round();
    CallRecord bad;
    bad.tool = "run_terminal";
    bad.failed = true;
    bad.error = "error: undefined reference to #";
    bad.binaries = {"make"};
    CallsFinished fc;
    fc.calls = {bad};
    fl.ws.record(fc.calls);
    p = fl.plan(fc);
    bool failure = false, deep = true;
    for (const auto& in : p)
        if (in.reason.rfind("failure", 0) == 0) {
            failure = true;
            deep = in.deep;
            chk(in.key == bad.error && in.where == Placement::AfterTools, "failure: keyed by the signature, after the tools");
        }
    chk(failure && deep, "failure: a first contract failure escalates to the pod");
    fl.ws.record(fc.calls);
    p = fl.plan(fc);
    deep = false;
    for (const auto& in : p)
        if (in.reason.rfind("failure", 0) == 0) deep = in.deep;
    chk(deep, "failure: a repeat is worth the pod's time");
    fl.ws.warn(bad.error);
    bool again = false;
    for (const auto& in : fl.plan(fc))
        if (in.reason.rfind("failure", 0) == 0) again = true;
    chk(!again, "failure: once spoken to, not again this turn");
    CallRecord rule;
    rule.tool = "run_terminal";
    rule.failed = true;
    rule.error = "[rule podman-not-docker] use podman";
    CallsFinished rc;
    rc.calls = {rule};
    Fixture rf;
    rf.ws.new_turn("q");
    rf.ws.new_round();
    rf.ws.record(rc.calls);
    bool spoke = false;
    for (const auto& in : rf.plan(rc))
        if (in.reason.rfind("failure", 0) == 0) spoke = true;
    chk(!spoke, "failure: a rule's own refusal is not an error to look up");

    // stall
    Fixture st;
    st.ws.new_turn("find the loader");
    st.ws.new_round();
    CallRecord same;
    same.tool = "read_file";
    same.digest = "read_file|{\"path\":\"/a\"}";
    st.ws.record({same});
    CallsFinished sc;
    sc.calls = {same};
    chk(st.plan(sc).empty() || st.plan(sc).front().reason.rfind("stall", 0) != 0, "stall: one call is not a loop");
    st.ws.record({same});
    p = st.plan(sc);
    bool stalled = false;
    for (const auto& in : p)
        if (in.reason == "stall: same call") {
            stalled = true;
            chk(in.notice && in.deep && in.query.text == "find the loader", "stall: a notice, the question as the query, the pod too");
        }
    chk(stalled, "stall: the same call twice");
    st.ws.set_stalled();
    bool twice = false;
    for (const auto& in : st.plan(sc))
        if (in.reason.rfind("stall", 0) == 0) twice = true;
    chk(!twice, "stall: once per turn");
    chk(StallTrigger::notice_text(st.ws, st.policy).find("same call") != std::string::npos, "stall: the notice names what happened");

    Fixture bl;
    bl.ws.new_turn("where is the config loader");
    bl.ws.new_round();
    for (const char* path : {"/a", "/b", "/c"}) {
        CallRecord b;
        b.tool = "list_dir";
        b.digest = std::string("list_dir|") + path;
        b.exploring = true;
        b.empty = true;
        bl.ws.record({b});
    }
    CallsFinished bc;
    bc.calls = {CallRecord{}};
    bool blind = false;
    for (const auto& in : bl.plan(bc))
        if (in.reason == "stall: blind") blind = true;
    chk(blind, "stall: three looks around that found nothing");
    chk(StallTrigger::notice_text(bl.ws, bl.policy).find("STOP guessing") != std::string::npos, "stall: the notice says to stop guessing");
}

// ================= notes =================
static Hit hit(const std::string& name, Kind kind, double score, const std::string& gist, bool body = true) {
    Hit h;
    h.card.uri.kind = kind;
    h.card.uri.id = name;
    h.card.title = name;
    h.card.gist = gist;
    h.card.has_body = body;
    h.score = score;
    return h;
}

static void test_deliverer() {
    Deliverer d;
    Shown s;
    s.skills = {hit("podman-deep-dive", Kind::Skill, 0.71, "Debug podman networking and symlink mess"), hit("podman-quadlet-ops", Kind::Skill, 0.64, "Operate quadlet units")};
    s.memory = {hit("1290233", Kind::Memory, 0.5, "never touch live pods")};
    s.memory[0].card.title = "invariant:podman";
    std::vector<Uri> offered;
    bool head_in = true;
    std::string n = d.note(s, "turn", 600, 1500, &offered, &head_in);
    chk(has(n, "<retrieval why=\"turn\">") && has(n, "</retrieval>"), "note: wrapped");
    chk(has(n, "podman-deep-dive 0.71") && has(n, "read_file(\"skill://podman-deep-dive\")"), "note: a pointer names the card, the score and how to open it");
    chk(has(n, "memory #1290233 [invariant:podman]") && has(n, "read_file(\"mem://1290233\")"), "note: a memory pointer carries its id");
    chk(offered.size() == 3 && !head_in, "note: the cards that made it in");

    Hit bodyless = hit("lost", Kind::Skill, 0.5, "a card without a body", false);
    Shown b;
    b.skills = {bodyless};
    chk(has(d.note(b, "turn", 600, 600), "(no body to open)"), "note: a card with no body says so instead of pointing nowhere");
    Hit tool = hit("btquant_run", Kind::Tool, 0.5, "run a backtest");
    Shown tl;
    tl.tools = {tool};
    chk(has(d.note(tl, "turn", 600, 600), "tool_describe(\"btquant_run\")"), "note: a deferred tool is opened with tool_describe");

    // a head opened for the model
    Body body;
    body.uri.id = "podman-deep-dive";
    body.text = "# podman-deep-dive\nStep one.\n";
    body.page = 1;
    body.pages = 3;
    body.more = "skill://podman-deep-dive#2";
    s.head = body;
    s.head_title = "podman-deep-dive";
    n = d.note(s, "turn", 600, 1500, &offered, &head_in);
    chk(head_in && has(n, "<skill name=\"podman-deep-dive\" page=\"1/3\">") && has(n, "Step one.") && has(n, "more: read_file(\"skill://podman-deep-dive#2\")"),
        "note: the head is opened for the model, with where it goes on");
    n = d.note(s, "turn", 600, 20, &offered, &head_in);
    chk(!head_in && !has(n, "<skill name"), "note: a head that does not fit the budget is not opened");

    // the pointer budget cuts at a line, never in the middle of one
    Shown many;
    for (int i = 0; i < 20; ++i) many.skills.push_back(hit("skill-" + std::to_string(i), Kind::Skill, 0.5, std::string(100, 'g')));
    offered.clear();
    n = d.note(many, "turn", 120, 1500, &offered, nullptr);
    chk(offered.size() > 0 && offered.size() < 10 && n.back() == '>', "note: the pointer budget keeps the note short");
    chk(d.note(Shown{}, "turn", 600, 600).empty(), "note: nothing to say is no note");

    // the ratio: tokens as the server counts them
    Deliverer heavy([] { return 2.0; });
    chk(heavy.tokens(std::string(400, 'x')) == 200 && d.tokens(std::string(400, 'x')) == 100, "tokens: chars/4 at the measured ratio, never under");
    Deliverer light([] { return 0.5; });
    chk(light.tokens(std::string(400, 'x')) == 100, "tokens: a ratio under 1 is not believed");

    chk(has(Deliverer::notice("blind_exploration", "stop"), "<system-notice reason=\"blind_exploration\">"), "notice: a system notice");
    WorkingSet ws;
    Uri u;
    u.id = "podman-deep-dive";
    ws.new_turn("q");
    ws.opened(u, "podman-deep-dive", 900);
    const auto r = Deliverer::reattach(ws.in_use(Kind::Skill, 2));
    chk(has(r, "<retrieval why=\"rebase\">") && has(r, "podman-deep-dive") && has(r, "left the window") && has(r, "read_file(\"skill://podman-deep-dive\")"),
        "reattach: the skill in use, as a pointer");
    chk(Deliverer::reattach({}).empty(), "reattach: nothing in use, nothing said");
}

// ================= the router =================
struct Stack {
    fs::path root;
    std::shared_ptr<FakePod> pod = std::make_shared<FakePod>();
    std::shared_ptr<SkillCatalogue> skills;
    std::shared_ptr<MemoryCatalogue> memory;
    std::unique_ptr<Router> router;
    std::vector<std::string> logs;
};

// open_memory: the memory open bar at a test size (the default 0.45 is fitted to the live catalogue)
static std::unique_ptr<Stack> make_stack(const fs::path& tmp, const std::string& name, Policy p = {}, bool open_memory = false) {
    auto s = std::make_unique<Stack>();
    s->root = tmp / name;
    const fs::path sk = s->root / "skills";
    write(sk / "devops" / "podman-deep-dive" / "SKILL.md",
          skill_md("podman-deep-dive", "Debug podman networking, storage and symlink mess in containers", "podman, containers, symlink",
                   "Check the container storage first.\n\n" + std::string(6000, 'p') + "\n"));
    write(sk / "devops" / "podman-quadlet-ops" / "SKILL.md",
          skill_md("podman-quadlet-ops", "Operate rootless podman containers and quadlet systemd units: restart, logs, drop-ins", "podman, quadlet, systemd", "Quadlet units live in the config dir.\n"));
    write(sk / "software-development" / "git-branch-workflow" / "SKILL.md",
          skill_md("git-branch-workflow", "Branch, rebase and merge safely; short commits", "git, branch, rebase", "Rebase before you merge.\n"));
    write(sk / "creative" / "songwriting" / "SKILL.md", skill_md("songwriting", "Write song lyrics and structure verses", "music, lyrics", "Verses and a chorus.\n"));
    s->pod->add("invariant:podman-symlinks", "Never replace a podman quadlet symlink with a copy: the units are linked from the repo.\n\nThe quadlet directory holds symlinks on purpose.");
    s->pod->add("bug:quadlet-undefined-reference", "error: undefined reference to quadlet helper after the update; fixed by relinking the quadlet generator");
    s->pod->add("decision:song-format", "Songs are written as plain lyrics files");
    s->skills = std::make_shared<SkillCatalogue>(std::vector<std::shared_ptr<SkillSource>>{std::make_shared<DiskSkills>(std::vector<fs::path>{sk})});
    s->memory = std::make_shared<MemoryCatalogue>(s->pod, s->root / "cache" / "memory-cards.jsonl");
    s->skills->refresh();
    s->memory->refresh();
    // small test catalogues: the calibrated thresholds are for 568 skills; the rule's shape is what is under test
    p.skills = Confidence{2, 2.0, 0.15, 0.30, 0};
    p.memory = Confidence{2, 2.0, 0.15, open_memory ? 0.20 : 2.0, 0};
    p.deep_ms = 60;
    p.deep_recall_ms = 400;
    s->router = std::make_unique<Router>(Router::Catalogues{s->skills, s->memory, nullptr}, p, s->pod);
    Stack* raw = s.get();
    s->router->on_log = [raw](const std::string& l) { raw->logs.push_back(l); };
    return s;
}

static TurnStarted turn(const std::string& text, int epoch = 0) {
    TurnStarted t;
    t.text = text;
    t.anchored = text;
    t.epoch = epoch;
    return t;
}

// quitting does not wait out a sync: the refresher cancels it, and what was fetched is kept
static void test_cancel() {
    auto pod = std::make_shared<FakePod>();
    for (int i = 0; i < 400; ++i) pod->add("decision:topic-" + std::to_string(i), "row " + std::to_string(i));
    pod->get_ms = 40;   // 16 batches of 25: a whole sync takes ~640 ms
    auto mem = std::make_shared<MemoryCatalogue>(pod);
    Refresher r({mem}, std::chrono::milliseconds(1), std::chrono::milliseconds(1));
    r.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));   // inside the first sync
    const auto t0 = std::chrono::steady_clock::now();
    r.stop();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    chk(ms < 250, "cancel: stop() does not wait out a sync (" + std::to_string(static_cast<int>(ms)) + " ms)");
    chk(pod->gets.load() < 16, "cancel: the rest of the sync was not fetched");
    chk(mem->ready() && mem->size() > 0 && mem->size() < 400, "cancel: what was fetched is searchable");
    pod->get_ms = 0;
    mem->refresh();
    chk(mem->size() == 400, "cancel: the flag is reset, the next refresh completes");

    // the maze's skill listing hears it too, and says "not ok" so a catalogue keeps its last good cards
    MazeSkills maze(pod);
    maze.cancel(true);
    chk(maze.list().empty() && !maze.ok(), "cancel: a cancelled maze listing is empty and not ok");
}

// a catalogue that only counts its refreshes
struct Counting : Catalogue {
    std::atomic<int> refreshes{0};
    Kind kind() const override { return Kind::Memory; }
    bool ready() const override { return true; }
    uint64_t generation() const override { return 0; }
    size_t size() const override { return 0; }
    std::vector<Hit> search(const Query&, int) const override { return {}; }
    std::optional<Body> open(const Uri&) override { return std::nullopt; }
    std::string map() const override { return ""; }
    void refresh() override { ++refreshes; }
};

// the refresher sleeps in the kernel between refreshes: nothing runs while it is idle, a poke is heard at once, a stop does not wait
static void test_refresher_parks() {
    using Clock = std::chrono::steady_clock;
    auto ms_since = [](Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); };
    auto cat = std::make_shared<Counting>();
    Refresher r({cat}, std::chrono::minutes(10), std::chrono::minutes(10));
    r.start();
    auto t0 = Clock::now();
    while (cat->refreshes < 1 && ms_since(t0) < 2000) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    chk(cat->refreshes == 1, "refresher: the first refresh is at once");
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    chk(cat->refreshes == 1, "refresher: idle between refreshes (" + std::to_string(cat->refreshes.load()) + " refreshes in 250 ms)");
    t0 = Clock::now();
    r.poke();
    while (cat->refreshes < 2 && ms_since(t0) < 2000) std::this_thread::sleep_for(std::chrono::microseconds(200));
    chk(cat->refreshes == 2 && ms_since(t0) < 30, "refresher: a poke is heard at once (" + std::to_string(ms_since(t0)) + " ms)");
    t0 = Clock::now();
    r.stop();
    chk(ms_since(t0) < 30, "refresher: stop() does not wait out the ten minutes (" + std::to_string(ms_since(t0)) + " ms)");
    r.start();   // and it can start again
    t0 = Clock::now();
    while (cat->refreshes < 3 && ms_since(t0) < 2000) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    chk(cat->refreshes == 3, "refresher: restarts");
    r.stop();
}

static void test_memory_catalogue(const fs::path& tmp) {
    auto s = make_stack(tmp, "memcat");
    chk(s->memory->ready() && s->memory->size() == 3, "memory: three curated rows are cards");
    Distiller d;
    const auto hits = s->memory->search(d.text("the podman quadlet symlink", [&](const std::string& t) { return s->memory->idf(t); }), 3);
    chk(!hits.empty() && hits[0].card.title == "invariant:podman-symlinks", "memory: found by what the row says, locally");
    Uri u;
    u.kind = Kind::Memory;
    u.id = hits.empty() ? "0" : hits[0].card.uri.id;
    const auto body = s->memory->open(u);
    chk(body && has(body->text, "[invariant:podman-symlinks]") && has(body->text, "symlinks on purpose"), "memory: opening is a primary-key read, label first");
    chk(has(s->memory->map(), "memory 3 curated"), "memory: the map");

    // the cache beside the binary: the next run knows the rows before the pod answers
    chk(fs::exists(s->root / "cache" / "memory-cards.jsonl"), "memory: cards are cached on disk");
    auto pod2 = std::make_shared<FakePod>();
    pod2->is_up = false;
    MemoryCatalogue cold(pod2, s->root / "cache" / "memory-cards.jsonl");
    cold.refresh();
    chk(cold.ready() && cold.size() == 3 && !cold.healthy(), "memory: pod down at launch: searchable from the cache, not healthy");
    MemoryCatalogue pre(pod2, s->root / "cache" / "memory-cards.jsonl");
    pre.preload();   // no refresh, no pod call: the cached rows alone
    chk(pre.ready() && pre.size() == 3 && !pre.healthy() && pod2->gets.load() == 0, "memory: preload() makes the cached rows searchable without touching the pod");
    auto pinned = std::make_shared<MemoryCatalogue>(pod2, s->root / "cache" / "memory-cards.jsonl", 4200,
                                                   std::map<std::string, std::string>{{u.id, "ariadne build test"}});
    pinned->preload();
    Router offline({nullptr, pinned, nullptr}, Policy{}, nullptr);
    TurnStarted turn;
    turn.skip_deep = true;
    turn.workspace = "/projects/ariadne";
    for (const char* ask : {"build the parser", "continue", "do it", "next"}) {
        turn.text = ask;
        const auto d = offline.on(turn);
        chk(has(d.note, "standing_memory") && has(d.note, "Never replace a podman quadlet symlink"),
            "standing memory gist delivered on successive workspace turns with the pod offline");
    }
    turn.workspace.clear();
    turn.text = "paint a landscape";
    chk(!has(offline.on(turn).note, "standing_memory"), "unrelated requests do not receive a standing memory");
    const int gets_before = s->pod->gets.load();
    s->memory->refresh();
    chk(s->pod->gets.load() == gets_before, "memory: an unchanged maze costs no row reads, only labels");
    s->pod->add("fact:new-row", "a row written during the session about quadlet generators");
    s->memory->refresh();
    chk(s->memory->size() == 4 && s->pod->gets.load() == gets_before + 1, "memory: a new row is fetched alone, by id");
    chk(MemoryCatalogue::gist_of_row("first paragraph\n\nsecond") == "first paragraph", "memory: the gist is the first paragraph");

    // a pod that flakes mid-listing is not a maze that lost its rows
    const size_t known = s->memory->size();
    for (const auto& r : s->pod->rows) s->pod->hidden.insert(r.id);
    s->pod->hidden.erase(s->pod->rows.front().id);   // one row of many came back
    s->memory->refresh();
    chk(s->memory->size() == known && !s->memory->healthy(), "memory: a listing far shorter than what is known changes nothing and says unhealthy");
    s->pod->hidden.clear();
    s->memory->refresh();
    chk(s->memory->healthy() && s->memory->size() == known, "memory: the next whole listing is healthy again");
}

static void test_router_turn(const fs::path& tmp) {
    auto s = make_stack(tmp, "turn");
    s->pod->recall_hits = {};
    auto d = s->router->on(turn("restart the podman quadlet units, the symlink mess is back"));
    chk(has(d.note, "<retrieval why=\"turn\">") && has(d.note, "podman-quadlet-ops"), "router: a question gets pointers from the catalogue at once: " + d.note.substr(0, 200));
    chk(has(d.note, "invariant:podman-symlinks"), "router: ... and the curated row that is about it");
    chk(!d.offered.empty() && d.skill != "", "router: what was offered is reported");
    chk(s->pod->recalls.load() == 1, "router: the pod's recall ran once");

    // the same question again in the same turn's epoch: not offered twice within a turn; a new turn offers again
    auto d2 = s->router->on(turn("restart the podman quadlet units, the symlink mess is back"));
    chk(has(d2.note, "podman-quadlet-ops") || has(d2.note, "podman-deep-dive"), "router: a new turn may offer the same pointer again");

    auto none = s->router->on(turn("thanks, that is all for today, see you tomorrow"));
    chk(none.offered.empty() && has(none.note, "recall_complete"), "router: an empty recall reports completion without a false offer");

    TurnStarted triv = turn("ok");
    triv.trivial = true;
    const int recalls_before = s->pod->recalls.load();
    chk(s->router->on(triv).note.empty() && s->pod->recalls.load() == recalls_before, "router: a trivial turn looks nothing up (no pod call)");
    chk(!s->logs.empty() && has(s->logs[0], "\"signal\":\"turn\"") && has(s->logs[0], "skill://"), "router: a log line says what was offered");
}

// The open a MODEL makes (read_file("skill://…") / skill_load) is the other half of an offer, and the
// one the router's own jsonl cannot carry. It has to reach the logbook, or the question "did the model
// open what it was offered" has no answer anywhere.
static void test_model_open_is_logged(const fs::path& tmp) {
    const fs::path log = tmp / "harness-open.jsonl";
    fs::remove(log);
    core::logbook::init(log.string(), core::logbook::Level::Debug);
    auto s = make_stack(tmp, "openlog");
    Uri u;
    u.kind = Kind::Skill;
    u.id = "podman-deep-dive";
    const auto body = s->router->open(u);
    core::logbook::close();
    chk(body.has_value(), "logbook: the model's open still returns the body");
    std::ifstream in(log);
    std::string line, found;
    int n = 0;
    while (std::getline(in, line)) {
        if (line.find("\"cat\":\"router\"") != std::string::npos && line.find("\"ev\":\"open\"") != std::string::npos) {
            found = line;
            ++n;
        }
    }
    chk(n == 1, "logbook: a model open writes exactly one router/open record");
    chk(has(found, "skill://podman-deep-dive") && has(found, "\"bytes\":") && has(found, "\"lvl\":\"debug\""),
        "logbook: the open record names the uri, its size and its level");
}

static void test_router_open_head(const fs::path& tmp) {
    Policy p;
    auto s = make_stack(tmp, "head", p);
    auto d = s->router->on(turn("the podman symlink container mess needs to stop"));
    chk(!d.opened.empty() && d.opened[0].id == "podman-deep-dive", "router: a confident skill's head is opened for the model");
    chk(has(d.note, "<skill name=\"podman-deep-dive\" page=\"1/") && has(d.note, "Check the container storage first."), "router: the head is in the note");
    chk(has(d.note, "more: read_file(\"skill://podman-deep-dive#2\")"), "router: ... and the way to the rest");
    chk(s->router->stats().opened_for.load() == 1, "router: counted as opened for the model");
    // the skill is in the window now: a second ask in the same epoch does not open it again
    auto d2 = s->router->on(turn("and the podman symlink container mess again"));
    chk(d2.opened.empty() && !has(d2.note, "<skill name=\"podman-deep-dive\""), "router: a skill already in the window is not opened twice");
    // a rebase: its text is gone; the reattach block says so
    s->router->on(Rebased{1, "q"});
    const std::string r = s->router->reattach();
    chk(has(r, "podman-deep-dive") && has(r, "left the window"), "router: after a rebase the skill in use is pointed to again: " + r);
    auto d3 = s->router->on(turn("the podman symlink container mess, once more", 1));
    chk(!d3.opened.empty(), "router: in the new epoch the head may open again");
    // auto_open off: pointers only
    Policy q;
    q.auto_open = false;
    auto s2 = make_stack(tmp, "head2", q);
    auto e = s2->router->on(turn("the podman symlink container mess needs to stop"));
    chk(e.opened.empty() && has(e.note, "podman-deep-dive"), "router: knowledge.auto_open: false offers the pointer only");
    // a body too large to open for the model
    Policy big;
    big.open_max_bytes = 100;
    auto s3 = make_stack(tmp, "head3", big);
    chk(s3->router->on(turn("the podman symlink container mess needs to stop")).opened.empty(), "router: a skill past open_max_bytes is only pointed to");
}

// A confident memory is read to the model, not pointed at: 872 pointers, 0 opens in the live log.
static void test_router_memory_head(const fs::path& tmp) {
    auto s = make_stack(tmp, "memhead", Policy{}, true);
    auto d = s->router->on(turn("restart the podman quadlet units, the symlink mess is back"));
    bool mem_opened = false;
    for (const auto& u : d.opened) mem_opened = mem_opened || u.kind == Kind::Memory;
    chk(mem_opened, "memory head: a confident curated row is opened for the model");
    chk(has(d.note, "<memory id=\"") && has(d.note, "label=\"invariant:podman-symlinks\"") && has(d.note, "Never replace a podman quadlet symlink"),
        "memory head: its text is in the note, fenced as a memory: " + d.note.substr(0, 300));
    chk(!has(d.note, "invariant:podman-symlinks]") || !has(d.note, "read_file(\"mem://500\")   "), "memory head: not also a pointer line");
    auto d2 = s->router->on(turn("and the podman quadlet symlink mess again"));
    chk(!has(d2.note, "<memory id=\""), "memory head: a memory already in the window is not opened twice");
    auto s2 = make_stack(tmp, "memhead2");   // the bar out of reach: a pointer, as before
    auto e = s2->router->on(turn("restart the podman quadlet units, the symlink mess is back"));
    chk(!has(e.note, "<memory id=\"") && has(e.note, "invariant:podman-symlinks"), "memory head: under the open bar the row is a pointer");
}

// Case A (W2 exit gate): the GGUF regression — the stored Limbo enum/format contract is
// retrieved and opened before parser changes. The model then inspects the current header and fixture.
static void test_router_gguf_contract(const fs::path& tmp) {
    auto s = make_stack(tmp, "gguf", Policy{}, true);
    s->pod->add("fact:limbo-gguf-vtype",
        "Limbo GGUF VType enum: U8=0, I8=1, U16=2, I16=3, U32=4, I32=5, F32=6, BOOL=7, STRING=8, ARRAY=9, U64=10, I64=11, F64=12");
    s->memory->refresh();
    auto d = s->router->on(turn("the limbo gguf vtype enum is wrong, fix the parser"));
    bool mem_opened = false;
    for (const auto& u : d.opened) mem_opened = mem_opened || u.kind == Kind::Memory;
    chk(mem_opened, "gguf contract: the stored enum is opened for the model before parser changes");
    chk(has(d.note, "U8=0") || has(d.note, "VType") || has(d.note, "gguf"),
        "gguf contract: the note carries the contract text: " + d.note.substr(0, 200));
}

// Case B (W2 exit gate): a first novel parser failure triggers targeted retrieval in the same
// turn, not after repeated blind retries.
static void test_router_first_failure(const fs::path& tmp) {
    auto s = make_stack(tmp, "first_failure");
    // establish a turn context without a deep recall (skip_deep isolates the failure trigger)
    TurnStarted t = turn("fix the gguf parser in src/gguf.cpp");
    t.skip_deep = true;
    s->router->on(t);
    const int recalls_before = s->pod->recalls.load();
    // a first-sighting novel parser error
    CallRecord bad;
    bad.tool = "run_terminal";
    bad.intent = "building the parser";
    bad.failed = true;
    bad.error = "error: unexpected token in gguf vtype enum";
    bad.binaries = {"make"};
    CallsFinished fc;
    fc.calls = {bad};
    s->router->on(fc);
    chk(s->pod->recalls.load() > recalls_before,
        "first failure: the pod was asked on the first sighting, not after repeats");
}

// The memory is owed to the turn: before a draft becomes the answer, the recall still in flight is waited for.
static void test_router_await(const fs::path& tmp) {
    context::Hit h;
    h.id = 900;
    h.label = "decision:something";
    h.content = "an earlier decision about quadlet generators that matters here a lot";
    h.score = 0.7;
    {
        auto s = make_stack(tmp, "await1");
        s->pod->recall_hits = {h};
        s->pod->recall_ms = 250;   // past deep_ms (60), inside deep_recall_ms (400)
        auto d = s->router->on(turn("restart the quadlet generator please"));
        chk(d.deep_late && s->router->deep_pending(), "await: the turn start could not wait it out: owed");
        const auto t0 = std::chrono::steady_clock::now();
        const auto held = s->router->await_deep();
        const double waited = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        chk(held && has(held->note, "an earlier decision about quadlet generators"), "await: the draft is held until the recall lands, and gets it");
        chk(waited < 350, "await: it waited for the answer, not for the whole budget (" + std::to_string(static_cast<int>(waited)) + " ms)");
        chk(!s->router->deep_pending() && !s->router->await_deep(), "await: once per turn");
        chk(s->router->stats().deep_held.load() == 1, "await: counted");
    }
    {   // slower than the whole budget: the draft stands, the answer is not lost
        auto s = make_stack(tmp, "await2");
        s->pod->recall_hits = {h};
        s->pod->recall_ms = 700;
        s->router->on(turn("restart the quadlet generator please"));
        const auto t0 = std::chrono::steady_clock::now();
        const auto held = s->router->await_deep();
        const double waited = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        chk(!held && waited < 450, "await: a pod slower than deep_recall_ms does not hold the answer past it (" + std::to_string(static_cast<int>(waited)) + " ms)");
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        const auto late = s->router->late();
        chk(late && has(late->note, "an earlier decision"), "await: ... and the answer still arrives with the next round");
    }
    {   // off: the draft is never held
        Policy p;
        p.deep_required = false;
        auto s = make_stack(tmp, "await3", p);
        s->pod->recall_hits = {h};
        s->pod->recall_ms = 200;
        s->router->on(turn("restart the quadlet generator please"));
        const auto t0 = std::chrono::steady_clock::now();
        chk(!s->router->await_deep() && std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() < 50,
            "await: knowledge.deep_required: false never waits");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }
    {   // the answer landed in time: nothing is owed, nothing is held
        auto s = make_stack(tmp, "await4");
        s->pod->recall_hits = {h};
        s->pod->recall_ms = 0;
        auto d = s->router->on(turn("restart the quadlet generator please"));
        chk(!d.deep_late && !s->router->await_deep(), "await: a recall that was in the note is not delivered twice");
    }
}

// A demand stand-in: the fold says this card was offered often and opened never. FixedOverlay lives further down
// this file, so the guard test carries its own.
struct DemandOverlay : Overlay {
    std::map<std::string, Demand> rows;
    Demand demand(const Uri& u) const override {
        const auto it = rows.find(u.str());
        return it == rows.end() ? Demand{} : it->second;
    }
};

// Demand refusal: a card the fold says is offered often and opened never stops taking slots, and the probe
// floor is what keeps it from being buried forever — a card never offered can never earn its way back.
static void test_demand_guard(const fs::path& tmp) {
    Policy p;
    p.auto_open = false;   // pointers only: an opened head would satisfy demand and release the guard
    auto s = make_stack(tmp, "demand_guard", p);
    Uri hub;
    hub.kind = Kind::Skill;
    hub.id = "podman-quadlet-ops";
    auto ov = std::make_shared<DemandOverlay>();
    ov->rows["skill://podman-quadlet-ops"] = Demand{20.0, 0.0, 0.03};   // twenty offers, none opened
    s->router->set_overlay(ov);

    int said = 0;
    for (int i = 0; i < 6; ++i) {
        auto d = s->router->on(turn("restart the podman quadlet systemd unit"));
        if (std::find(d.offered.begin(), d.offered.end(), hub) != d.offered.end()) ++said;
    }
    chk(said == 1, "guard: a refused card is offered once, then its window closes (" + std::to_string(said) + " of 6)");
    chk(s->router->stats().refused.load() >= 5, "guard: the declined slots are counted");

    // the probe: once the window has run out it is offered again, once
    int probe = 0;
    for (int i = 0; i < 6; ++i) {
        auto d = s->router->on(turn("restart the podman quadlet systemd unit again"));
        if (std::find(d.offered.begin(), d.offered.end(), hub) != d.offered.end()) ++probe;
    }
    chk(probe == 1, "guard: the probe floor says it once per window, never zero forever (" + std::to_string(probe) + " of 6)");

    // The model reads it. That clears the closed window, but the fold's decayed counts still say refused, so it
    // comes back on the probe cadence rather than every turn — one open does not erase nineteen refusals.
    s->router->open(hub);
    s->router->on(turn("restart the podman quadlet systemd unit once more"));   // drains the open; its body is in the window
    s->router->on(Rebased{1, "q"});                                             // ... and leaves it
    int again = 0;
    for (int i = 0; i < 6; ++i) {
        auto d = s->router->on(turn("restart the podman quadlet systemd unit again", 1));
        if (std::find(d.offered.begin(), d.offered.end(), hub) != d.offered.end()) ++again;
    }
    chk(again == 1, "guard: an open clears the closed window but keeps the probe cadence (" + std::to_string(again) + " of 6)");

    // a card the overlay knows nothing about is left alone
    auto bare = make_stack(tmp, "demand_bare", p);
    auto b = bare->router->on(turn("restart the podman quadlet systemd unit"));
    chk(std::find(b.offered.begin(), b.offered.end(), hub) != b.offered.end(), "guard: no demand row, no verdict, no suppression");
}

static void test_router_budget(const fs::path& tmp) {
    Policy p;
    p.max_turn_tokens = 30;   // far too little
    auto s = make_stack(tmp, "budget", p);
    auto d = s->router->on(turn("the podman symlink container mess needs to stop"));
    chk(d.opened.empty(), "budget: a head that does not fit the turn's room is not opened");
    chk(Deliverer().tokens(d.note) <= 60, "budget: the note stays inside the room it was given (" + std::to_string(Deliverer().tokens(d.note)) + " tokens)");
    Policy none;
    none.auto_route = false;
    auto s2 = make_stack(tmp, "noroute", none);
    chk(s2->router->on(turn("the podman symlink container mess needs to stop")).offered.empty(), "budget: skills.auto_route: false offers nothing on its own");
}

static void test_router_deep(const fs::path& tmp) {
    // the pod answers slowly: the turn does not wait past the deadline; the answer rides a later round
    auto s = make_stack(tmp, "deep");
    context::Hit h;
    h.id = 900;
    h.label = "decision:something";
    h.content = "an earlier decision about quadlet generators that matters here a lot";
    h.score = 0.7;
    s->pod->recall_hits = {h};
    s->pod->recall_ms = 400;
    const auto t0 = std::chrono::steady_clock::now();
    auto d = s->router->on(turn("restart the quadlet generator please"));
    const double waited = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    chk(waited < 300, "deep: the turn waited its deadline, not the pod (" + std::to_string(waited) + " ms)");
    chk(d.deep_late && !has(d.note, "an earlier decision"), "deep: a slow answer is marked late and not in the note");
    std::this_thread::sleep_for(std::chrono::milliseconds(450));
    const auto late = s->router->late();
    chk(late && has(late->note, "an earlier decision about quadlet generators"), "deep: the late answer is delivered with a later round");
    chk(!s->router->late(), "deep: once");
    chk(s->router->stats().deep_late.load() == 1, "deep: counted");

    // a question about the past waits for the pod
    auto s2 = make_stack(tmp, "deep2");
    s2->pod->recall_hits = {h};
    s2->pod->recall_ms = 150;
    auto past = s2->router->on(turn("what did we decide about the quadlet generator last time?"));
    chk(!past.deep_late && has(past.note, "an earlier decision about quadlet generators"), "deep: a question about the past waits for the pod's answer");

    // an interrupt stops the wait
    auto s3 = make_stack(tmp, "deep3");
    s3->pod->recall_hits = {h};
    s3->pod->recall_ms = 600;
    std::atomic<bool> stop{false};
    s3->router->cancelled = [&] { return stop.load(); };
    std::thread killer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        stop = true;
    });
    const auto t1 = std::chrono::steady_clock::now();
    s3->router->on(turn("what did we decide about the quadlet generator last time?"));
    const double w3 = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
    killer.join();
    chk(w3 < 300, "deep: an interrupted turn does not wait the pod out (" + std::to_string(w3) + " ms)");
    std::this_thread::sleep_for(std::chrono::milliseconds(650));   // let the detached job finish before its pod goes away

    // the pod down: pointers still come, from the catalogue
    auto s4 = make_stack(tmp, "deep4");
    s4->pod->is_up = false;
    auto down = s4->router->on(turn("restart the podman quadlet units"));
    chk(has(down.note, "podman-quadlet-ops") && s4->pod->recalls.load() == 0, "deep: pod down: the catalogue still answers, nothing waits");
}

// a recall still running when the next turn starts is not that turn's answer: it is let go and the new turn asks its own
// The pod is asked BETWEEN turns, about what the session is working on. A recall takes 6-24 s on a
// pod on another machine, so a question that arrives after the ask finds its answer already being
// written. The query is a guess, and everything here follows from that: the answer is background
// unless a real question adopts it, and the pod is never asked two things at once.
static void test_router_prefetch(const fs::path& tmp) {
    auto s = make_stack(tmp, "prefetch1");
    s->pod->echo_query = true;
    s->pod->recall_ms = 200;
    s->router->on(turn("QUESTIONONE how do the quadlet generators restart"));
    std::this_thread::sleep_for(std::chrono::milliseconds(260));
    const auto first = s->router->late();
    chk(first && has(first->note, "QUESTIONONE"), "prefetch: turn 1's answer landed, so the pod is free");
    const int asked = s->pod->recalls.load();
    s->router->prefetch("questionidle restart the quadlet units");
    // the ask happens on its own thread: give it the round trip it needs, and no more
    for (int i = 0; i < 40 && s->pod->recalls.load() == asked; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    chk(s->pod->recalls.load() == asked + 1, "prefetch: the pod is asked between turns");
    chk(s->router->stats().deep_proactive.load() == 1, "prefetch: counted as asked on a guess");
    s->router->prefetch("questionidle restart the quadlet units");
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    chk(s->pod->recalls.load() == asked + 1, "prefetch: the same guess is not asked twice");
    chk(s->router->stats().deep_proactive.load() == 1, "prefetch: and is not counted twice");

    // A question arriving while the guess is still running TAKES IT OVER rather than queueing a
    // second one behind it: a pod that answers one at a time would otherwise answer this turn last.
    auto d = s->router->on(turn("questionidle restart the quadlet units"));
    chk(s->pod->recalls.load() == asked + 1, "prefetch: no second question is put behind the first");
    chk(s->router->stats().deep_adopted.load() == 1, "prefetch: the question adopted the running guess");
    chk(has(d.note, "questionidle"), "prefetch: the adopted answer is this turn's note (" + d.summary + ")");
    chk(!d.deep_late, "prefetch: and it landed in time, because the pod had a head start");

    auto changed = make_stack(tmp, "prefetch-topic-change");
    changed->pod->echo_query = true;
    changed->pod->recall_ms = 80;
    changed->router->prefetch("previous question about quadlet units");
    const auto fresh = changed->router->on(turn("remember the audio device setting"));
    chk(has(fresh.deep.block, "audio device") && changed->router->stats().deep_adopted.load() == 0,
        "an in-flight prediction cannot answer a different question");

    // A guess that lands with nobody to hand it to is background for the next turn, and says so.
    auto s2 = make_stack(tmp, "prefetch2");
    s2->pod->echo_query = true;
    s2->pod->recall_ms = 120;
    s2->router->prefetch("QUESTIONIDLE2 the open ledger: t3 finish the plan mirror");
    std::this_thread::sleep_for(std::chrono::milliseconds(200));   // it landed; no turn took it
    auto d2 = s2->router->on(turn("QUESTIONLATER where is the ledger kept"));
    chk(d2.carried && has(d2.note, "QUESTIONIDLE2"), "prefetch: the earlier guess rides the next turn");
    chk(has(d2.note, "Recalled between turns"), "prefetch: and says it was a guess, not an answer");
    chk(s2->router->stats().deep_adopted.load() == 0, "prefetch: a landed guess is not adopted, it is carried");

    // The switch: an operator who does not want the head start pays nothing for it.
    auto s3 = make_stack(tmp, "prefetch3");
    {
        Policy p;
        p.proactive = false;
        p.deep_ms = 60;
        auto off = make_stack(tmp, "prefetch3off", p);
        off->pod->echo_query = true;
        off->router->prefetch("QUESTIONIDLE3 the open ledger");
        chk(off->pod->recalls.load() == 0, "prefetch: knowledge.proactive false means no call at all");
        chk(off->router->stats().deep_proactive.load() == 0, "prefetch: and nothing counted");
    }
    s3->pod->echo_query = true;
    s3->router->prefetch("");
    chk(s3->pod->recalls.load() == 0, "prefetch: an empty guess asks nothing");
}

static void test_router_deep_turns(const fs::path& tmp) {
    // A recall is the answer to the QUESTION that asked it, not a property of the turn that was open
    // when it was submitted. A pod on another machine -- a tunnel to a second box -- answers after
    // its turn has closed, and dropping that answer is what made a slow maze mute. It is carried
    // instead, delivered exactly once, and it says which question it belongs to. The deadline
    // decides only which turn WAITS; it never decides whether the answer is ever spoken.
    auto s = make_stack(tmp, "deepturns1");
    s->pod->echo_query = true;
    s->pod->first_recall_ms = 700;   // turn 1's recall outlives its turn
    auto d1 = s->router->on(turn("QUESTIONONE how do the quadlet generators restart"));
    chk(d1.deep_late && d1.deep.block.empty(), "carry: turn 1's slow recall is late");
    auto d2 = s->router->on(turn("what did we decide earlier about QUESTIONTWO the kernel cache?"));
    chk(has(d2.deep.block, "QUESTIONTWO"), "carry: turn 2 got a recall of its own question");
    chk(!has(d2.note, "QUESTIONONE"), "carry: turn 2 was not handed an answer that had not arrived yet");
    chk(s->pod->recalls.load() == 2 && s->router->stats().deep_in.load() == 1, "carry: two recalls asked, one delivered in turn");
    std::this_thread::sleep_for(std::chrono::milliseconds(800));   // turn 1's recall ends; nobody has taken it
    const auto old = s->router->late();
    chk(old && old->carried && has(old->note, "QUESTIONONE"), "carry: turn 1's answer arrives after its turn, marked as its own");
    chk(old && has(old->note, "Answered late"), "carry: and it says in words which question it answers");
    chk(!s->router->late(), "carry: once");
    chk(s->router->stats().deep_carried.load() == 1, "carry: counted");

    // the same through late(): this turn's answer first, then the earlier one when it lands
    auto s2 = make_stack(tmp, "deepturns2");
    s2->pod->echo_query = true;
    s2->pod->first_recall_ms = 450;
    s2->pod->recall_ms = 200;
    s2->router->on(turn("QUESTIONONE how do the quadlet generators restart"));
    auto e2 = s2->router->on(turn("QUESTIONTWO restart the kernel cache units"));
    chk(e2.deep_late && !has(e2.note, "QUESTIONONE"), "carry: turn 2's own recall is late, not turn 1's");
    std::this_thread::sleep_for(std::chrono::milliseconds(250));   // turn 2's is in, turn 1's still running
    const auto late = s2->router->late();
    chk(late && has(late->note, "QUESTIONTWO") && !has(late->note, "QUESTIONONE"), "carry: late() brings this turn's answer first");
    std::this_thread::sleep_for(std::chrono::milliseconds(450));   // turn 1's ends
    const auto older = s2->router->late();
    chk(older && older->carried && has(older->note, "QUESTIONONE"), "carry: then turn 1's, carried");
    chk(!s2->router->late(), "carry: two answers, two notes, no third");

    // and a turn start speaks what the last one could not wait for
    auto s4 = make_stack(tmp, "deepcarry4");
    s4->pod->echo_query = true;
    s4->pod->first_recall_ms = 500;
    s4->router->on(turn("QUESTIONCARRY where is the ledger kept"));
    std::this_thread::sleep_for(std::chrono::milliseconds(600));   // it landed; the turn was over
    auto next = s4->router->on(turn("QUESTIONNEXT continue with the ledger"));
    chk(next.carried && has(next.note, "QUESTIONCARRY"), "carry: the next turn start speaks the earlier answer");
    chk(s4->router->stats().deep_carried.load() == 1, "carry: at a turn start it is counted too");

    // The deadline is measured, not assumed: a pod on a tunnel to another machine is slower AT
    // ARRIVAL, and the only number that knows how much slower is the last answer's own clock. After
    // one 200 ms answer, a 60 ms deadline no longer cuts the next one off.
    auto s5 = make_stack(tmp, "deepmeasured5");
    s5->pod->echo_query = true;
    s5->pod->recall_ms = 200;   // three times the configured patience
    s5->router->on(turn("QUESTIONSLOW how do the quadlet generators restart"));
    std::this_thread::sleep_for(std::chrono::milliseconds(260));
    const auto measured = s5->router->late();   // this delivery is the measurement
    chk(measured && has(measured->note, "QUESTIONSLOW"), "patience: the slow answer was carried");
    const auto t0 = std::chrono::steady_clock::now();
    auto waited = s5->router->on(turn("QUESTIONWAIT restart the kernel cache units"));
    const double spent = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    chk(has(waited.deep.block, "QUESTIONWAIT") && !waited.deep_late, "patience: the next turn waited the pod's own time, and got the answer");
    chk(spent > 120, "patience: it waited longer than the configured 60 ms (" + std::to_string(spent) + " ms)");

    // a recall that landed and that nobody has taken is handed over by the next mid-turn trigger, not replaced by a new question
    auto s3 = make_stack(tmp, "deepkept");
    s3->pod->echo_query = true;
    s3->pod->first_recall_ms = 200;
    auto k1 = s3->router->on(turn("QUESTIONKEPT restart the quadlet units"));
    chk(k1.deep_late, "kept: the recall is late");
    std::this_thread::sleep_for(std::chrono::milliseconds(320));   // it has landed
    CallRecord same;
    same.tool = "read_file";
    same.digest = "read_file|{\"path\":\"/a\"}";
    CallsFinished sc;
    sc.calls = {same};
    s3->router->on(sc);
    auto k2 = s3->router->on(sc);   // the same call twice: the stall trigger asks for a deep recall
    chk(has(k2.deep.block, "QUESTIONKEPT"), "kept: the landed recall rides the stall note");
    chk(s3->pod->recalls.load() == 1, "kept: no second question while one was waiting (" + std::to_string(s3->pod->recalls.load()) + " recalls)");
}

static void test_router_midturn(const fs::path& tmp) {
    auto s = make_stack(tmp, "mid");
    s->router->on(turn("fix the songwriting skill"));
    CallsFinished cf;
    CallRecord c;
    c.tool = "run_terminal";
    c.intent = "Checking the quadlet units";
    c.binaries = {"podman"};
    c.paths = {"/srv/mazemaker/quadlet/db.container"};
    cf.calls = {c};
    auto d = s->router->on(cf);
    chk(has(d.note, "<retrieval why=\"shift:") && has(d.note, "podman-quadlet-ops"), "mid-turn: a shift to podman after a batch: a note after the tools: " + d.note.substr(0, 120));
    auto again = s->router->on(cf);
    chk(again.note.empty(), "mid-turn: the same topic next round: nothing");

    // a failure with a known error
    CallRecord bad;
    bad.tool = "run_terminal";
    bad.failed = true;
    bad.error = "error: undefined reference to quadlet helper";
    bad.binaries = {"make"};
    CallsFinished fc;
    fc.calls = {bad};
    s->router->on(CallsFinished{});   // advance a round
    s->router->on(CallsFinished{});
    auto f = s->router->on(fc);
    chk(has(f.note, "bug:quadlet-undefined-reference"), "mid-turn: a failure finds the maze's row about that error: " + f.note.substr(0, 160));

    // a stall: the same call twice
    CallRecord same;
    same.tool = "read_file";
    same.digest = "read_file|{\"path\":\"/a\"}";
    CallsFinished sc;
    sc.calls = {same};
    s->router->on(sc);
    auto st = s->router->on(sc);
    chk(has(st.note, "<system-notice reason=\"repeated_call\">") && has(st.note, "NEVER repeat it"), "mid-turn: the same call twice: a redirect notice");
    auto st2 = s->router->on(sc);
    chk(!has(st2.note, "system-notice"), "mid-turn: the notice is given once per turn");
}

struct RecSink : EventSink {
    std::vector<Event> got;
    void emit(Event&& e) noexcept override { got.push_back(std::move(e)); }
    int count(Event::Type t) const {
        int n = 0;
        for (const auto& e : got) n += e.type == t;
        return n;
    }
};

// ---- opened_q_ overflow: a refusal is counted AND forwarded, never a silent miss ----
// opened_q_ is SlotRing<64, Opened>. Seven tens of opens arrive with nobody draining: the ring
// holds 64 and the rest cannot reach the agent thread's demand channel. Two things must be true —
// the count names them, and each one still reaches the sink, so the working set's silence is a
// number in the log line rather than a read the demand guard never saw.
static void test_router_opened_overflow(const fs::path& tmp) {
    auto s = make_stack(tmp, "opened_overflow");
    auto rec = std::make_shared<RecSink>();
    s->router->set_sink(rec);
    const int n = 70, slots = 64;
    for (int i = 0; i < n; ++i) {
        Uri u; u.kind = Kind::Memory; u.id = "overflow-" + std::to_string(i);
        s->router->note_opened(u, "row " + std::to_string(i), 400);
    }
    const uint64_t lost = s->router->stats().opened_lost.load();
    chk(lost == static_cast<uint64_t>(n - slots),
        "overflow: a full opened ring counts every refusal (" + std::to_string(lost) + " of " + std::to_string(n) + ")");
    chk(rec->count(Event::Type::OpenedByModel) == n - slots,
        "overflow: a refused open goes straight to the sink instead of being lost");
    // The 64 slots the ring accepted drain at the turn boundary, oldest first.
    s->router->on(CallsFinished{});
    chk(rec->count(Event::Type::OpenedByModel) == n,
        "overflow: the accepted opens reach the sink at the boundary too, so nothing is missed");
    chk(s->router->stats().opened_lost.load() == lost, "overflow: draining the ring does not change the count");
}

static void test_router_events(const fs::path& tmp) {
    auto s = make_stack(tmp, "events");
    auto rec = std::make_shared<RecSink>();
    s->router->set_sink(rec);
    s->pod->recall_hits = {};
    auto d = s->router->on(turn("restart the podman quadlet units, the symlink mess is back"));
    chk(rec->count(Event::Type::TurnStart) == 1, "events: a turn start is emitted once");
    chk(rec->count(Event::Type::Offered) == static_cast<int>(d.offered.size()) && !d.offered.empty(), "events: one Offered per pointer");
    bool scored = false;
    for (const auto& e : rec->got)
        if (e.type == Event::Type::Offered && e.matched >= 2 && e.mass > 0 && !e.terms.empty()) scored = true;
    chk(scored, "events: an Offered carries the hit's evidence and the query terms");
    chk(rec->count(Event::Type::OpenedByRouter) == static_cast<int>(d.opened.size()), "events: the auto-opened head is emitted");

    Uri u = d.offered.front();
    s->router->note_opened(u, u.id, 400);
    CallRecord c;
    c.tool = "read_file";
    c.digest = "read_file|a";
    CallsFinished cf;
    cf.calls = {c};
    s->router->on(cf);
    chk(rec->count(Event::Type::OpenedByModel) == 1, "events: a model open is emitted on the agent thread");
    chk(rec->count(Event::Type::Calls) == 1, "events: one Calls event per call");

    s->router->end_turn();
    chk(s->router->stats().opened_lost.load() == 0, "live turn: the opened ring refused nothing, so a ring is the right shape here");
    s->router->note_tripwire("podman-not-docker");
    s->router->on(Rebased{});
    chk(rec->count(Event::Type::TurnEnd) == 1 && rec->count(Event::Type::Tripwire) == 1 && rec->count(Event::Type::Rebase) == 1, "events: turn end, tripwire and rebase");
    uint32_t prev_turn = 0;
    bool mono = true;
    for (const auto& e : rec->got) { mono = mono && e.turn >= prev_turn; prev_turn = e.turn; }
    chk(mono, "events: turn numbers never go back");
}

static void test_router_tools(const fs::path& tmp) {
    auto s = make_stack(tmp, "tools");
    Resolver r(*s->router);

    auto j = core::json_parse(*r.read("skill://podman-quadlet-ops"));
    chk(core::json_get(j, "uri") && core::json_get(j, "text") && has(core::json_get(j, "text")->str, "Quadlet units live"), "read: skill:// opens a skill through the file verb");
    const auto big = core::json_parse(*r.read("skill://podman-deep-dive"));
    chk(core::json_get(big, "more") && has(core::json_get(big, "more")->str, "skill://podman-deep-dive#2") && core::json_get(big, "page")->str.rfind("1/", 0) == 0,
        "read: a long skill comes a page at a time and names the next");
    const auto p2 = core::json_parse(*r.read("skill://podman-deep-dive#2"));
    chk(core::json_get(p2, "page") && core::json_get(p2, "page")->str.rfind("2/", 0) == 0, "read: #2 is the second page");
    const auto mem = core::json_parse(*r.read("mem://" + std::to_string(500)));
    chk(core::json_get(mem, "text") && has(core::json_get(mem, "text")->str, "invariant:podman-symlinks"), "read: mem:// opens a curated row");
    chk(!r.read("/etc/passwd") && !r.read("src/main.cpp") && !r.read("https://x.org/a"), "read: a file path is not ours: nullopt, the file read goes on");
    const auto miss = core::json_parse(*r.read("skill://podman-quadlet"));
    chk(core::json_get(miss, "error") && has(core::json_get(miss, "error")->str, "close: podman-quadlet-ops"), "read: a near name gets suggestions");
    chk(!r.read("skill://x/../../etc/passwd"), "read: a path with .. is refused as an address");

    // find
    core::Json args = core::json_obj({{"query", std::make_shared<core::Json>(core::json_str("quadlet units podman"))}});
    const auto f = core::json_parse(r.find(args));
    const auto* hits = core::json_get(f, "hits");
    chk(hits && !hits->arr.empty(), "find: hits for what the words are about");
    if (hits && !hits->arr.empty()) {
        const auto& top = *hits->arr[0];
        chk(core::json_get(top, "uri") && core::json_get(top, "strength") && core::json_get(top, "read") && core::json_get(top, "matched"), "find: uri, strength, how to read it, why it matched");
    }
    core::Json none = core::json_obj({{"query", std::make_shared<core::Json>(core::json_str("zzzz qqqq"))}});
    const auto nf = core::json_parse(r.find(none));
    chk(core::json_get(nf, "hint") && core::json_get(nf, "hits")->arr.empty(), "find: nothing matched: a hint, not an empty shrug");
    core::Json kinds = core::json_obj({{"query", std::make_shared<core::Json>(core::json_str("quadlet"))},
                                       {"kinds", std::make_shared<core::Json>(core::json_arr({std::make_shared<core::Json>(core::json_str("memory"))}))}});
    const auto mf = core::json_parse(r.find(kinds));
    bool all_memory = true;
    for (const auto& h : core::json_get(mf, "hits")->arr) all_memory = all_memory && core::json_get(*h, "kind")->str == "memory";
    chk(all_memory && !core::json_get(mf, "hits")->arr.empty(), "find: kinds narrows it to memory");
    chk(core::json_get(core::json_parse(r.find(core::json_obj())), "error"), "find: a query is required");

    // skill_load: the old way in
    core::Json sl = core::json_obj({{"name", std::make_shared<core::Json>(core::json_str("git-branch-workflow"))}});
    const auto l = core::json_parse(r.skill_load(sl));
    chk(core::json_get(l, "name")->str == "git-branch-workflow" && has(core::json_get(l, "text")->str, "Rebase before you merge"), "skill_load: still works, the same page");
    // ---- the census names every group, and names the route to the names it counts ----
    std::string smap;
    for (const auto& l : s->router->map())
        if (l.rfind("skills ", 0) == 0) smap = l;
    chk(has(smap, "devops 2") && has(smap, "software-development 1") && has(smap, "creative 1"),
        "the census names every group, not just the biggest few");
    chk(!has(smap, "+ groups") && has(smap, "skills_list(") && has(smap, "skill://"),
        "the census counts nothing silently: it says where the names come from");

    // skills_list: the names behind a count, a page at a time, names only
    core::Json g = core::json_obj({{"group", std::make_shared<core::Json>(core::json_str("devops"))}});
    const auto gl = core::json_parse(r.skills_list(g));
    chk(core::json_get(gl, "names") && core::json_get(gl, "names")->arr.size() == 2 && core::json_get(gl, "total")->num == 2.0,
        "skills_list: one group gives exactly its names and the total");
    chk(core::json_get(gl, "open") && has(core::json_get(gl, "open")->str, "skill://"),
        "skills_list: it says how to open what it listed");

    const std::string all_s = r.skills_list(core::json_obj());
    const auto al = core::json_parse(all_s);
    chk(core::json_get(al, "names")->arr.size() == 4 && core::json_get(al, "group")->str == "all",
        "skills_list: no group means every group");
    bool prefixed = true;
    for (const auto& e : core::json_get(al, "names")->arr) prefixed = prefixed && e && has(e->str, "/");
    chk(prefixed, "skills_list: across groups a name carries its group, so it is unambiguous");
    chk(all_s.size() < 900, "skills_list: names only - no descriptions, no bodies");

    core::Json pg = core::json_obj({{"k", std::make_shared<core::Json>(core::json_num(2))}});
    const auto p1 = core::json_parse(r.skills_list(pg));
    chk(core::json_get(p1, "names")->arr.size() == 2 && core::json_get(p1, "more"),
        "skills_list: a page says what is behind it");
    core::Json pg2 = core::json_obj({{"k", std::make_shared<core::Json>(core::json_num(2))},
                                     {"offset", std::make_shared<core::Json>(core::json_num(2))}});
    const auto p2j = core::json_parse(r.skills_list(pg2));
    chk(core::json_get(p2j, "names")->arr.size() == 2 && !core::json_get(p2j, "more"),
        "skills_list: the next page, and the last one promises nothing more");

    core::Json bad = core::json_obj({{"group", std::make_shared<core::Json>(core::json_str("nosuchgroup"))}});
    chk(core::json_get(core::json_parse(r.skills_list(bad)), "error"),
        "skills_list: a group that is not one is an error, not an empty page");
    core::Json far = core::json_obj({{"offset", std::make_shared<core::Json>(core::json_num(99))}});
    chk(core::json_get(core::json_parse(r.skills_list(far)), "error"),
        "skills_list: an offset past the end says so, it does not return empty");


    // every open is remembered: after a rebase the skill is pointed to again
    s->router->on(turn("something else entirely about nothing in particular"));
    s->router->on(Rebased{1, "q"});
    chk(has(s->router->reattach(), "git-branch-workflow") || has(s->router->reattach(), "podman"), "opens by the model are what the router remembers: " + s->router->reattach());
    chk(core::json_get(Resolver::find_schema(), "parameters") && core::json_get(Resolver::skill_load_schema(), "description"), "schemas for the registry");
}

// ================= the prompt: one voice =================
static void test_prompt() {
    {   // the engine's parallelism reaches the model, in the words that fit what it really is
        PromptComposer::Harness h;
        h.fan = 32;
        h.slots = 8;
        const std::string wide = PromptComposer::harness_contract(h);
        chk(has(wide, "decodes 8 conversations at once") && has(wide, "ONE batch") && has(wide, "up to 32"),
            "prompt: a wide engine is named, with the batch and its ceiling");
        chk(!has(wide, "up to three"), "prompt: the old ceiling is gone");
        h.slots = 1;
        const std::string one = PromptComposer::harness_contract(h);
        chk(has(one, "one conversation at a time") && has(one, "not to go faster") && !has(one, "ONE batch"),
            "prompt: one slot says delegation is for context, not speed");
        h.slots = 0;
        const std::string remote = PromptComposer::harness_contract(h);
        chk(!has(remote, "conversations at once") && !has(remote, "one conversation at a time") && has(remote, "PARALLEL"),
            "prompt: an engine we cannot ask is not described");
        h.slots = 8;
        h.depth = 1;
        chk(has(PromptComposer::harness_contract(h), "delegate child"), "prompt: a child still knows it is one");
        chk(!has(PromptComposer::harness_contract(h), "Isolated desktop"), "prompt: no desktop tools -> no desktop line");
        h.desktop = true;
        chk(has(PromptComposer::harness_contract(h), "Isolated desktop"), "prompt: desktop tools add desktop line");
        const std::string dc = PromptComposer::desktop_contract();
        chk(has(dc, "<desktop-live>") && has(dc, "desktop_act") && has(dc, "Calibrate geometry ONCE"),
            "prompt: desktop_contract enforces live-stream multi-step batching and calibrate-once discipline");
    }
    PromptComposer::Contract c;
    const std::string both = PromptComposer::retrieval_contract(c);
    chk(has(both, "<retrieval> notes") && has(both, "MUST be opened") && has(both, "read_file(\"skill://name\")") && has(both, "read_file(\"mem://id\")"), "prompt: the contract names the pointers and how to open them");
    chk(has(both, "NEVER guess a path") && has(both, "find(") && has(both, "run the command"), "prompt: never guess, find first, live state is a command");
    chk(has(both, "mazemaker_remember") && has(both, "already writes every finished turn"), "prompt: save only distilled facts");
    chk(!has(both, "RECALL FIRST") && !has(both, "NO EXCEPTIONS") && !has(both, "session_search") && !has(both, "already done"), "prompt: none of the three old voices");
    chk(both.size() < 1800, "prompt: the contract is short (" + std::to_string(both.size()) + " chars)");   // 1500 until 2026-11-12: the memory block got its own line
    c.memory = false;
    c.find = false;
    const std::string small = PromptComposer::retrieval_contract(c);
    chk(!has(small, "mem://") && !has(small, "mazemaker_remember") && !has(small, "find("), "prompt: only what exists is promised");
    c.skills = false;
    chk(!has(PromptComposer::retrieval_contract(c), "skill://"), "prompt: no skill catalogue, no skill://");

    {   // the engineering preflight: names the organs this turn has, points at retrieval, never repeats it
        PromptComposer::Contract full;
        const std::string ep = PromptComposer::engineering_preflight_contract(full);
        chk(has(ep, "## Engineering preflight") && has(ep, "<memory-context>") && has(ep, "mem://") &&
                has(ep, "find()") && has(ep, "skill catalogue"),
            "prompt: the preflight names every organ the turn has");
        chk(has(ep, "source of truth") && has(ep, "revisioned lead") && has(ep, "retrieve now"),
            "prompt: the preflight inspects the source and treats memory as a lead");
        chk(!has(ep, "read_file(\"mem://id\")") && !has(ep, "read_file(\"skill://"),
            "prompt: the preflight does not repeat the retrieval mechanics");
        chk(ep.size() < 900, "prompt: the preflight is short (" + std::to_string(ep.size()) + " chars)");
        PromptComposer::Contract nofind;
        nofind.find = false;
        chk(!has(PromptComposer::engineering_preflight_contract(nofind), "find()"),
            "prompt: no find tool, no find() promise");
        PromptComposer::Contract bare;
        bare.memory = false;
        bare.skills = false;
        bare.find = false;
        const std::string none = PromptComposer::engineering_preflight_contract(bare);
        chk(!has(none, "mem://") && !has(none, "find(") && !has(none, "skill catalogue") &&
                has(none, "source of truth"),
            "prompt: with no organs, the preflight says only what to inspect");
    }

    c.learn = false;
    const std::string wf = PromptComposer::workflow_contract(c);
    chk(has(wf, "## Workflow") && has(wf, "a plan first") && has(wf, "was run and its result was looked at"), "prompt: the workflow plans first and verifies by running");
    chk(has(wf, "Fix the cause") && has(wf, "guidelines you read and adapt"), "prompt: fix the cause, skills are guidelines not a ritual");
    chk(!has(wf, "Close a turn"), "prompt: no closing line when learning is off");
    c.learn = true;
    chk(has(PromptComposer::workflow_contract(c), "Close a turn"), "prompt: learning adds the close-the-turn line");
    chk(wf.size() < 1500, "prompt: the workflow contract is short (" + std::to_string(wf.size()) + " chars)");

    chk(PromptComposer::instructions_mode("", true) == PromptComposer::Instructions::Verbatim, "prompt: the maze protocol reaches the model by default");
    chk(PromptComposer::instructions_mode("", false) == PromptComposer::Instructions::Verbatim, "prompt: another server's notes stay");
    chk(PromptComposer::instructions_mode("verbatim", true) == PromptComposer::Instructions::Verbatim && PromptComposer::instructions_mode("OFF", false) == PromptComposer::Instructions::Off,
        "prompt: configurable per server");
    chk(PromptComposer::server_instructions(PromptComposer::Instructions::Harness, "RECALL FIRST").empty() &&
            PromptComposer::server_instructions(PromptComposer::Instructions::Off, "x").empty() &&
            PromptComposer::server_instructions(PromptComposer::Instructions::Verbatim, "keep me") == "keep me",
        "prompt: harness and off drop the text, verbatim keeps it");
    PromptComposer pc;
    pc.section("one").section("   ").section("two\n").section("");
    chk(pc.str() == "one\n\ntwo", "prompt: sections in order, empty ones skipped");
    chk(PromptComposer::catalogue_map({"skills 3: a 2", "", "memory 1"}).find("- skills 3: a 2\n- memory 1") != std::string::npos && PromptComposer::catalogue_map({"", ""}).empty(),
        "prompt: the catalogue map lists what exists");
}

static void test_policy() {
    core::Config cfg(core::parse_yaml("knowledge:\n  deep_ms: 900\n  budget:\n    turn_tokens: 400\n    hint_tokens: 200\n  confidence:\n    offer_score: 0.2\n"
                                      "    open_score: 0.4\n  mid_turn:\n    stall: false\nskills:\n  auto_route: false\n"));
    const Policy p = Policy::from(cfg);
    chk(p.deep_ms == 900 && p.turn_tokens == 400 && p.hint_tokens == 200 && p.skills.offer_score == 0.2 && p.skills.open_score == 0.4, "policy: knobs from config.yaml");
    chk(!p.stall && p.shift && p.failure && !p.auto_route, "policy: switches");
    chk(p.failure_tokens > p.hint_tokens && p.stall_tokens > p.failure_tokens, "policy: a failure or a stall may say a little more than a shift");
    const Policy d = Policy::from(core::Config(core::Json{}));
    chk(d.skills.min_matched == 2 && d.skills.offer_mass == 9.5 && d.skills.offer_score == 0.15 && d.skills.open_score == 0.40 && d.skills.calibrated_at == 502,
        "policy: the defaults are the measured numbers, fitted at 502 skills");
    chk(d.memory.open_score == 0.45 && d.deep_required && d.shift_deep && d.deep_tokens == 2500 && d.max_turn_tokens == 4000,
        "policy: a memory opens, the recall is owed to the turn, a shift asks the pod, the deep leg has its own room");
    {
        const Policy c = Policy::from(core::Config(core::parse_yaml(
            "knowledge:\n  deep_required: false\n  budget:\n    deep_tokens: 800\n  confidence:\n    memory_open_score: 0.6\n  mid_turn:\n    shift_deep: false\n")));
        chk(!c.deep_required && c.deep_tokens == 800 && c.memory.open_score == 0.6 && !c.shift_deep, "policy: the new knobs read from config.yaml");
    }
    {   // a config that pins a mass pins the catalogue size it was fitted at: a moved default may not rescale it
        const Policy c = Policy::from(core::Config(core::parse_yaml("knowledge:\n  confidence:\n    offer_mass: 6.5\n    calibrated_at: 568\n")));
        chk(c.skills.offer_mass == 6.5 && c.skills.calibrated_at == 568, "policy: calibrated_at is read beside offer_mass");
        Policy old_bar = d;
        old_bar.skills.offer_mass = 6.5;
        old_bar.skills.calibrated_at = 568;
        chk(c.skills.needed(568) == old_bar.skills.needed(568) && c.skills.needed(568) == 6.5,
            "policy: at the size it was fitted at, a pinned mass is the bar as written");
    }
    Hit h;
    h.matched = 2;
    h.mass = 10.0;
    h.score = 0.2;
    chk(d.skills.offers(h) && !d.skills.opens(h), "policy: offered, not opened at 0.20");
    h.score = 0.45;
    chk(d.skills.opens(h), "policy: opened at 0.45");
    h.matched = 1;
    chk(!d.skills.offers(h), "policy: one matched term is not enough, however well it scores");
    chk(d.skills.needed(502) > 9.49 && d.skills.needed(502) < 9.51, "policy: the measured bar at the size it was measured at");
    chk(d.skills.needed(20) > 4.0 && d.skills.needed(20) < 5.0 && d.skills.needed(3700) > 12.0, "policy: the bar follows ln(catalogue size): lower for twenty skills, higher for thousands");
    chk(d.skills.needed(1) >= 1.0 && d.skills.needed(0) == 9.5, "policy: never under 1; size 0 means the absolute bar");
    Hit small;
    small.matched = 2;
    small.mass = 4.8;
    small.score = 0.3;
    chk(!d.skills.offers(small) && d.skills.offers(small, 20), "policy: two good terms in a catalogue of twenty are enough");
    h.matched = 3;
    h.mass = 3.0;
    chk(!d.skills.offers(h), "policy: little evidence is not enough");
}

// the learn overlay's curated weights reach the maze's rows too, not only the skills
struct FixedOverlay : Overlay {
    std::map<std::string, double> priors;
    std::map<std::string, Demand> demands;
    uint64_t ver = 1;
    double prior(const Uri& u) const override {
        const auto it = priors.find(u.str());
        return it == priors.end() ? 1.0 : it->second;
    }
    Demand demand(const Uri& u) const override {
        const auto it = demands.find(u.str());
        return it == demands.end() ? Demand{} : it->second;
    }
    uint64_t version() const override { return ver; }
};

static void test_memory_priors_reach_the_score() {
    auto pod = std::make_shared<FakePod>();
    pod->add("fact:quadlet-dir", "quadlet units live in the config dir, linked from the repo");
    pod->add("fact:quadlet-dir-again", "quadlet units live in the config dir, linked from the repo");
    auto ov = std::make_shared<FixedOverlay>();
    MemoryCatalogue cat(pod, {});   // no cache file: the rows come from the pod alone
    cat.set_overlay(ov);
    cat.refresh();
    const uint64_t g0 = cat.generation();

    Query q;
    q.terms.push_back({"quadlet", 1.0f});
    q.terms.push_back({"config", 1.0f});
    const auto flat = cat.search(q, 2);
    chk(flat.size() == 2, "memory: both rows match the query");
    chk(flat[0].card.prior == 1.0 && flat[0].card.uri.id == "500", "memory: with no curated prior the row with the higher raw wins");

    ov->priors["mem://500"] = 0.6;   // the curator punished this row; the uri key is mem://<id>
    ov->ver = 2;
    cat.refresh();
    chk(cat.generation() > g0, "memory: a moved overlay version rebuilds the index with no row changed");
    const auto cut = cat.search(q, 2);
    chk(cut.size() == 2 && cut[0].card.uri.id == "501", "memory: a curated prior reorders the rows");
    chk(cut[1].card.prior == 0.6, "memory: the prior lands on the card the router sees");
    // the prior multiplies the score outright: the punished row keeps 0.6 of what it scored before
    chk(std::fabs(cut[1].score - 0.6 * flat[0].score) < 1e-3, "memory: the prior scales the score, not just the order");

    const uint64_t g1 = cat.generation();
    cat.refresh();
    chk(cat.generation() == g1, "memory: no new overlay version, no rebuild");

    // learned terms reach the maze's rows the same way priors do
    auto pod2 = std::make_shared<FakePod>();
    pod2->add("fact:nothing-matches", "quadlet units live in the config dir");
    Query far;
    far.terms.push_back({"symlink", 1.0f});
    MemoryCatalogue plain(pod2, {});
    plain.refresh();
    chk(plain.search(far, 1).empty(), "memory: the vocabulary gap: nothing matches before learning");

    struct TermOverlay : Overlay {
        std::vector<Term> t;
        uint64_t version() const override { return 1; }
        void learned_terms(const Uri&, std::vector<Term>& out) const override { out = t; }
    };
    auto ov2 = std::make_shared<TermOverlay>();
    ov2->t = {{"symlink", 2.0f}};
    MemoryCatalogue lifted(pod2, {});
    lifted.set_overlay(ov2);
    lifted.refresh();
    chk(!lifted.search(far, 1).empty(), "memory: a promoted term lifts the row over the gap");
}

int main() {
    const fs::path tmp = fs::temp_directory_path() / ("dd_know_router_test_" + std::to_string(::getpid()));
    fs::remove_all(tmp);
    fs::create_directories(tmp);

    test_records();
    test_working_set();
    test_triggers();
    test_deliverer();
    test_memory_catalogue(tmp);
    test_memory_priors_reach_the_score();
    test_cancel();
    test_refresher_parks();
    test_router_turn(tmp);
    test_router_open_head(tmp);
    test_router_memory_head(tmp);
    test_router_gguf_contract(tmp);
    test_router_first_failure(tmp);
    test_router_await(tmp);
    test_model_open_is_logged(tmp);
    test_router_budget(tmp);
    test_router_deep(tmp);
    test_router_prefetch(tmp);
    test_router_deep_turns(tmp);
    test_demand_guard(tmp);
    test_router_midturn(tmp);
    test_router_events(tmp);
    test_router_opened_overflow(tmp);
    test_router_tools(tmp);
    test_prompt();
    test_policy();

    fs::remove_all(tmp);
    if (g_fail) std::printf("%d FAILED\n", g_fail);
    else std::printf("all know router tests passed\n");
    return g_fail ? 1 : 0;
}
