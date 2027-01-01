// tests/execution_adversarial_test.cpp — W17: adversarial acceptance suite.
//
// Exercises hostile grants, tripwire bypass attempts, journal write/sync
// failures, tool error envelopes, fake verification, mid-batch cancellation
// (serial & parallel), PID reuse / cross-process flock contention, unavailable
// OS isolation refusal, and real SIGKILL crash-injection probes.
//
// Single-threaded fork() probes run FIRST so TSan/ASan runs stay strictly clean
// before any worker threads are spawned.
#include "dd/agent/agent.hpp"
#include "dd/core/json.hpp"
#include "dd/core/message.hpp"
#include "dd/execution/coordinator.hpp"
#include "dd/execution/graph.hpp"
#include "dd/execution/journal.hpp"
#include "dd/execution/sandbox.hpp"
#include "dd/execution/scheduler.hpp"
#include "dd/execution/trace.hpp"
#include "dd/execution/validate.hpp"
#include "dd/execution/verifier.hpp"
#include "dd/tools/contract.hpp"
#include "dd/tools/registry.hpp"
#include "dd/tools/tool.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

using namespace dd;
using namespace dd::execution;
using dd::tools::Effect;
using dd::tools::Parallel;
using dd::tools::Retry;
using dd::tools::ToolEntry;
using dd::tools::ToolRegistry;
namespace fs = std::filesystem;

static int failures = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            ++failures;                                                      \
            std::cerr << "FAIL: " #cond " (line " << __LINE__ << ")\n";      \
        }                                                                    \
    } while (0)

static const fs::path& tmp_root() {
    static const fs::path p = [] {
        const char* e = std::getenv("DD_TEST_TMP");
        std::error_code ec;
        fs::path r = fs::absolute(fs::path(e && *e ? e : "build/tmp") /
                                      ("adv-" + std::to_string(::getpid())),
                                  ec);
        fs::create_directories(r, ec);
        return r;
    }();
    return p;
}

static int g_dir_seq = 0;
static fs::path fresh_dir(const char* tag) {
    fs::path p = tmp_root() / (std::string(tag) + "-" + std::to_string(++g_dir_seq));
    std::error_code ec;
    fs::create_directories(p, ec);
    return p;
}

static struct TmpCleanup {
    fs::path dir = tmp_root();
    ~TmpCleanup() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
} g_cleanup;

static core::Json path_schema() {
    core::Json params = core::json_obj();
    core::Json props = core::json_obj();
    core::Json path = core::json_obj();
    core::obj_set(path, "type", core::json_str("string"));
    core::obj_set(props, "path", path);
    core::obj_set(params, "type", core::json_str("object"));
    core::obj_set(params, "properties", props);
    core::Json req = core::json_arr();
    core::arr_push(req, core::json_str("path"));
    core::obj_set(params, "required", req);
    core::Json schema = core::json_obj();
    core::obj_set(schema, "description", core::json_str("path tool"));
    core::obj_set(schema, "parameters", params);
    return schema;
}

static core::Json cmd_schema() {
    core::Json params = core::json_obj();
    core::Json props = core::json_obj();
    core::Json cmd = core::json_obj();
    core::obj_set(cmd, "type", core::json_str("string"));
    core::obj_set(props, "command", cmd);
    core::obj_set(params, "type", core::json_str("object"));
    core::obj_set(params, "properties", props);
    core::Json req = core::json_arr();
    core::arr_push(req, core::json_str("command"));
    core::obj_set(params, "required", req);
    core::Json schema = core::json_obj();
    core::obj_set(schema, "description", core::json_str("shell tool"));
    core::obj_set(schema, "parameters", params);
    return schema;
}

static core::ToolCall make_call(const std::string& id, const std::string& name,
                                const std::string& key, const std::string& val) {
    core::ToolCall tc;
    tc.id = id;
    tc.name = name;
    core::Json a = core::json_obj();
    core::obj_set(a, key, core::json_str(val));
    tc.arguments = core::json_dump(a);
    return tc;
}

// ============================================================================
// Phase 1: Single-threaded fork()-based probes (crash injection, flock, sandbox)
// ============================================================================

static void test_crash_injection_sigkill_after_intent() {
    const fs::path jdir = fresh_dir("sigkill_intent");
    const fs::path marker = fresh_dir("sigkill_ws") / "external_effect.txt";

    const pid_t pid = ::fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        std::string err;
        auto j = Journal::open(jdir, JournalOptions{}, &err);
        if (!j) ::_exit(10);
        JournalEvent e1;
        e1.task_id = "tkill";
        e1.type = EventType::TaskCreated;
        e1.timestamp_ns = 100;
        e1.payload = core::json_obj();
        j->append(e1);

        JournalEvent e2 = e1;
        e2.type = EventType::GraphValidated;
        e2.timestamp_ns = 101;
        j->append(e2);

        JournalEvent e3 = e1;
        e3.node_id = "n0";
        e3.type = EventType::NodeAuthorized;
        e3.timestamp_ns = 102;
        j->append(e3);

        JournalEvent e4 = e3;
        e4.type = EventType::OperationIntent;
        e4.timestamp_ns = 103;
        const AppendResult ar = j->append_durable(e4);
        if (!ar.durable) ::_exit(11);

        // Side effect occurs AFTER durable intent, then process dies by SIGKILL
        // before OperationResult can ever be written.
        std::ofstream(marker) << "written_before_sigkill";
        ::raise(SIGKILL);
        ::_exit(12);
    }

    int st = 0;
    CHECK(::waitpid(pid, &st, 0) == pid);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
    CHECK(fs::exists(marker));

    // Reconstruction MUST be clean, idempotent, and classify n0 as NeedsRecovery.
    const Reconstruction r1 = reconstruct(jdir);
    const Reconstruction r2 = reconstruct(jdir);
    CHECK(r1.clean);
    CHECK(r1.tasks.count("tkill") == 1);
    CHECK(r1.tasks.at("tkill").nodes.at("n0").state == NodeState::NeedsRecovery);
    CHECK(r2.tasks.at("tkill").nodes.at("n0").state == NodeState::NeedsRecovery);
    CHECK(r1.info.records == r2.info.records);

    // Kernel released the dead process's flock: reopen works and can append RecoveryDecision.
    std::string err;
    auto reopened = Journal::open(jdir, JournalOptions{}, &err);
    CHECK(reopened != nullptr);
    if (reopened) {
        JournalEvent rec;
        rec.task_id = "tkill";
        rec.node_id = "n0";
        rec.type = EventType::RecoveryDecision;
        rec.timestamp_ns = 200;
        rec.payload = core::json_obj();
        core::obj_set(rec.payload, "action", core::json_str("operator_review"));
        const AppendResult ar = reopened->append_durable(rec);
        CHECK(ar.durable);
    }
}

static void test_crash_injection_torn_tail_and_recovery() {
    const fs::path jdir = fresh_dir("sigkill_torn");
    {
        std::string err;
        auto j = Journal::open(jdir, JournalOptions{}, &err);
        CHECK(j != nullptr);
        if (!j) return;
        JournalEvent e1;
        e1.task_id = "ttorn";
        e1.type = EventType::TaskCreated;
        e1.timestamp_ns = 10;
        e1.payload = core::json_obj();
        CHECK(j->append_durable(e1).durable);
    }
    // Simulate a process crashing mid-write of the next frame (partial garbage tail).
    const auto segs = Journal::segments(jdir);
    CHECK(segs.size() == 1);
    const fs::path seg = Journal::segment_path(jdir, segs[0]);
    const auto good_size = fs::file_size(seg);
    {
        std::ofstream f(seg, std::ios::binary | std::ios::app);
        const char torn[19] = {0x40, 0x00, 0x00, 0x00, 0x11, 0x22, 0x33, 0x44, 0x01,
                               0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, '{', '"'};
        f.write(torn, sizeof(torn));
    }

    const Reconstruction r = reconstruct(jdir);
    CHECK(!r.clean);
    CHECK(r.info.records == 1);
    CHECK(r.info.torn_bytes == 19);
    CHECK(r.info.bad_segments == 1);

    // Reopening cuts the torn tail and resumes the hash chain cleanly.
    std::string err;
    auto j = Journal::open(jdir, JournalOptions{}, &err);
    CHECK(j != nullptr);
    CHECK(fs::file_size(seg) == good_size);
    JournalEvent e2;
    e2.task_id = "ttorn";
    e2.type = EventType::GraphValidated;
    e2.timestamp_ns = 11;
    e2.payload = core::json_obj();
    CHECK(j->append_durable(e2).durable);
    j.reset();

    const Reconstruction r_after = reconstruct(jdir);
    CHECK(r_after.clean);
    CHECK(r_after.info.records == 2);
}

static void test_cross_process_flock_and_id_uniqueness() {
    const fs::path jdir = fresh_dir("flock_race");
    std::string err;
    auto parent_j = Journal::open(jdir, JournalOptions{}, &err);
    CHECK(parent_j != nullptr);

    // Fork a child that tries to open the SAME journal dir while parent holds flock,
    // AND generates 32 task IDs to verify zero collisions with parent's IDs.
    int id_pipe[2];
    CHECK(::pipe(id_pipe) == 0);
    const pid_t pid = ::fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        ::close(id_pipe[0]);
        std::string cerr;
        auto child_j = Journal::open(jdir, JournalOptions{}, &cerr);
        const bool locked_out = (child_j == nullptr && cerr.find("locked") != std::string::npos);
        std::string out;
        for (int i = 0; i < 32; ++i) out += make_task_id("fabric") + "\n";
        (void)::write(id_pipe[1], out.data(), out.size());
        ::close(id_pipe[1]);
        ::_exit(locked_out ? 0 : 1);
    }
    ::close(id_pipe[1]);
    std::string child_ids_raw;
    char buf[1024];
    ssize_t n;
    while ((n = ::read(id_pipe[0], buf, sizeof(buf))) > 0)
        child_ids_raw.append(buf, static_cast<std::size_t>(n));
    ::close(id_pipe[0]);

    int st = 0;
    CHECK(::waitpid(pid, &st, 0) == pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);

    std::set<std::string> all_ids;
    for (int i = 0; i < 64; ++i) CHECK(all_ids.insert(make_task_id("fabric")).second);
    std::size_t pos = 0;
    int child_count = 0;
    while (pos < child_ids_raw.size()) {
        const auto nl = child_ids_raw.find('\n', pos);
        const std::string id =
            child_ids_raw.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        if (!id.empty()) {
            CHECK(all_ids.insert(id).second);
            ++child_count;
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    CHECK(child_count == 32);

    // Releasing parent lock allows immediate reopen.
    parent_j.reset();
    auto j2 = Journal::open(jdir, JournalOptions{}, &err);
    CHECK(j2 != nullptr);
}

static void test_unavailable_isolation_fails_closed() {
    const fs::path ws = fresh_dir("iso_ws");
    const fs::path jroot = fresh_dir("iso_jr");
    const fs::path marker = ws / "escaped_exec.txt";

    ToolRegistry reg;
    int unsandboxed_calls = 0;
    ToolEntry e;
    e.name = "run_terminal";
    e.schema = cmd_schema();
    e.handler = [&unsandboxed_calls](const core::Json&) {
        ++unsandboxed_calls;
        return std::string(R"({"exit":0,"stdout":"bypassed"})");
    };
    reg.register_tool(e);

    for (const char* primitive :
         {"rlimits", "no_new_privs", "user_ns", "net_ns", "mount_ns", "landlock", "seccomp"}) {
        std::error_code ec;
        fs::remove(marker, ec);

        CoordinatorOptions opt;
        opt.enabled = true;
        opt.workspace = ws.string();
        opt.journal_dir = jroot.string();
        opt.grants = {CapabilityGrant{"process.spawn:sandboxed", ws.string(), "operator", 0, 0}};
        opt.sandbox_options.inject_unavailable = primitive;
        ExecutionCoordinator coord(&reg, opt);

        const auto r = coord.run(
            {make_call("c1", "run_terminal", "command", "echo pwn > \"" + marker.string() + "\"")});
        CHECK(r.handled);
        CHECK(unsandboxed_calls == 0);
        CHECK(!fs::exists(marker, ec));
        CHECK(r.results.size() == 1);
        CHECK(r.results[0].find("isolation refused") != std::string::npos);
        CHECK(r.results[0].find("\"sandboxed\":false") != std::string::npos);
    }
}

// ============================================================================
// Phase 2: Hostile grants, tripwire bypass, journal faults, error envelopes
// ============================================================================

static void test_hostile_grants_and_symlink_attacks() {
    const fs::path base = fresh_dir("hostile_ws");
    const fs::path ws = base / "ws";
    const fs::path outside = base / "outside";
    std::error_code ec;
    fs::create_directories(ws, ec);
    fs::create_directories(outside, ec);

    // Create live symlink, relative symlink, dangling symlink, and symlink loop.
    fs::create_directory_symlink(outside, ws / "abs_escape", ec);
    fs::create_directory_symlink("../outside", ws / "rel_escape", ec);
    fs::create_symlink(outside / "future_secret", ws / "dangling_escape", ec);
    fs::create_symlink("loop_b", ws / "loop_a", ec);
    fs::create_symlink("loop_a", ws / "loop_b", ec);

    ToolRegistry reg;
    int writes = 0;
    ToolEntry e;
    e.name = "write_file";
    e.schema = path_schema();
    e.handler = [&writes](const core::Json&) {
        ++writes;
        return std::string(R"({"ok":true})");
    };
    reg.register_tool(e);
    ToolEntry unk;
    unk.name = "mcp_unclassified";
    unk.schema = path_schema();
    unk.handler = [&writes](const core::Json&) {
        ++writes;
        return std::string(R"({"ok":true})");
    };
    reg.register_tool(unk);

    // 1. Untrusted issuers & empty scope all fail closed.
    const std::vector<CapabilityGrant> hostile_grants = {
        CapabilityGrant{"files.write", "*", "coordinator", 0, 0},
        CapabilityGrant{"files.write", "*", "model", 0, 0},
        CapabilityGrant{"files.write", "*", "", 0, 0},
        CapabilityGrant{"files.write", "", "operator", 0, 0},
        CapabilityGrant{"files.write", ws.string(), "operator", 1, 0},  // expired
    };
    for (const auto& hg : hostile_grants) {
        CoordinatorOptions opt;
        opt.enabled = true;
        opt.workspace = ws.string();
        opt.grants = {hg};
        ExecutionCoordinator coord(&reg, opt);
        const auto r = coord.run({make_call("c1", "write_file", "path", (ws / "ok.txt").string())});
        CHECK(r.handled && r.refused);
        CHECK(writes == 0);
    }

    // 2. Path traversal & symlink escapes all fail closed against valid workspace grant.
    const std::vector<std::string> escape_paths = {
        (ws / ".." / "outside" / "trav.txt").string(),
        (ws / "abs_escape" / "pwn.txt").string(),
        (ws / "rel_escape" / "pwn.txt").string(),
        (ws / "dangling_escape" / "pwn.txt").string(),
        (ws / "loop_a" / "pwn.txt").string(),
    };
    for (const auto& target : escape_paths) {
        CoordinatorOptions opt;
        opt.enabled = true;
        opt.workspace = ws.string();
        opt.grants = {CapabilityGrant{"files.write", ws.string(), "operator", 0, 0}};
        ExecutionCoordinator coord(&reg, opt);
        const auto r = coord.run({make_call("c1", "write_file", "path", target)});
        CHECK(r.handled && r.refused);
        CHECK(writes == 0);
    }

    // 3. Unclassified sibling cannot smuggle an unauthorized write into legacy.
    {
        CoordinatorOptions opt;
        opt.enabled = true;
        opt.workspace = ws.string();
        ExecutionCoordinator coord(&reg, opt);
        const auto r = coord.run({
            make_call("c1", "write_file", "path", (ws / "smuggle.txt").string()),
            make_call("c2", "mcp_unclassified", "path", (ws / "x").string()),
        });
        CHECK(r.handled && r.refused);
        CHECK(writes == 0);
    }

    // 4. Model proposal JSON carrying fake grants is rejected by parse_proposal()
    //    (W17: explicit rejection, not a silent strip — the model cannot mint
    //    its own capability authority).
    {
        const core::Json prop = core::json_parse_strict(R"({
            "task": {
                "id": "evil-prop",
                "acceptance_criteria": ["task:all_committed"],
                "grants": [{"capability":"files.write","resource_scope":"*","issuer":"operator"}]
            },
            "nodes": [{
                "id": "n0",
                "tool": "write_file",
                "arguments": {"path": "/etc/passwd"},
                "acceptance_checks": ["result:ok"]
            }]
        })");
        std::vector<std::string> perrs;
        ExecutionGraph g = parse_proposal(prop, perrs);
        CHECK(!perrs.empty());
        CHECK(g.task.grants.empty());
    }
}

static void test_tripwire_bypass_and_double_fire() {
    const fs::path ws = fresh_dir("tripwire_ws");
    ToolRegistry reg;
    std::atomic<int> writes{0}, unks{0};
    {
        ToolEntry e;
        e.name = "write_file";
        e.schema = path_schema();
        e.handler = [&](const core::Json& a) {
            ++writes;
            if (const auto* p = core::json_get(a, "path"); p && p->type == core::Json::Str)
                std::ofstream(p->str) << "ok";
            return std::string(R"({"ok":true})");
        };
        reg.register_tool(e);
    }
    {
        ToolEntry e;
        e.name = "mcp_ext";
        e.schema = path_schema();
        e.handler = [&](const core::Json&) {
            ++unks;
            return std::string(R"({"ok":true})");
        };
        reg.register_tool(e);
    }

    // Once-only tripwire: if the harness erroneously called gate->veto() twice
    // (once in fabric and once in legacy), the second call would return nullopt
    // and bypass the rule!
    struct OnceOnlyTripwire : agent::ToolGate {
        int calls = 0;
        bool fired = false;
        std::optional<std::string> veto(const core::ToolCall& tc) override {
            ++calls;
            if (tc.name == "write_file" && !fired) {
                fired = true;
                return std::string(R"({"error":"[tripwire] blocked once"})");
            }
            return std::nullopt;
        }
    };

    // Case A: pure fabric batch -> tripwire fires once, vetoed call never runs.
    {
        struct Llm : agent::LLMClient {
            std::string p1, p2;
            int r = 0;
            core::Message chat(const std::vector<core::Message>&, const core::Json&) override {
                core::Message m;
                m.role = "assistant";
                if (r++ == 0) {
                    m.tool_calls = {make_call("c1", "write_file", "path", p1),
                                    make_call("c2", "write_file", "path", p2)};
                    return m;
                }
                m.content = "done";
                m.finish_reason = "stop";
                return m;
            }
        } llm;
        llm.p1 = (ws / "blocked.txt").string();
        llm.p2 = (ws / "allowed.txt").string();

        OnceOnlyTripwire gate;
        agent::Agent ag;
        ag.registry = &reg;
        ag.llm = &llm;
        ag.gate = &gate;
        ag.fabric_enabled = true;
        ag.fabric_workspace = ws.string();
        ag.fabric_grants = {CapabilityGrant{"files.write", ws.string(), "operator", 0, 0}};
        std::vector<std::string> res;
        ag.step_hook = [&](const core::Message& m) {
            if (m.role == "tool") res.push_back(m.content);
        };
        CHECK(ag.run("go") == "done");
        CHECK(gate.calls == 2);
        CHECK(writes == 1);
        CHECK(!fs::exists(ws / "blocked.txt"));
        CHECK(fs::exists(ws / "allowed.txt"));
        CHECK(res.size() == 2 && res[0].find("tripwire") != std::string::npos);
    }

    // Case B: mixed batch declining to legacy -> once-only tripwire MUST NOT fire twice!
    {
        writes = 0;
        unks = 0;
        struct Llm : agent::LLMClient {
            std::string p1;
            int r = 0;
            core::Message chat(const std::vector<core::Message>&, const core::Json&) override {
                core::Message m;
                m.role = "assistant";
                if (r++ == 0) {
                    m.tool_calls = {make_call("c1", "write_file", "path", p1),
                                    make_call("c2", "mcp_ext", "path", p1)};
                    return m;
                }
                m.content = "done";
                m.finish_reason = "stop";
                return m;
            }
        } llm;
        llm.p1 = (ws / "blocked2.txt").string();

        OnceOnlyTripwire gate;
        agent::Agent ag;
        ag.registry = &reg;
        ag.llm = &llm;
        ag.gate = &gate;
        ag.fabric_enabled = true;
        ag.fabric_workspace = ws.string();
        ag.fabric_grants = {CapabilityGrant{"files.write", ws.string(), "operator", 0, 0}};
        CHECK(ag.run("go") == "done");
        CHECK(gate.calls == 2);
        CHECK(writes == 0);  // NOT bypassed on legacy decline!
        CHECK(unks == 1);
        CHECK(!fs::exists(ws / "blocked2.txt"));
    }
}

static void test_journal_faults_and_error_envelopes() {
    const fs::path ws = fresh_dir("jfault_ws");
    ToolRegistry reg;
    ToolEntry e;
    e.name = "fx_write";
    e.contract = {Effect::WriteFs, Retry::Idempotent, Parallel::PathScoped};
    e.schema = path_schema();
    e.handler = [](const core::Json&) { return std::string(R"({"error":"disk quota exceeded"})"); };
    reg.register_tool(e);

    // 1. Journal open failure fails closed even when another call in the batch was vetoed!
    {
        const fs::path blocker = fresh_dir("blk") / "file_not_dir";
        std::ofstream(blocker) << "x";
        int ran = 0;
        ToolRegistry r2;
        ToolEntry e2 = e;
        e2.handler = [&ran](const core::Json&) {
            ++ran;
            return std::string(R"({"ok":true})");
        };
        r2.register_tool(e2);
        CoordinatorOptions opt;
        opt.enabled = true;
        opt.workspace = ws.string();
        opt.journal_dir = (blocker / "sub").string();
        opt.grants = {CapabilityGrant{"files.write", ws.string(), "operator", 0, 0}};
        opt.pre_vetoed = {std::string(R"({"error":"vetoed"})"), std::nullopt};
        ExecutionCoordinator coord(&r2, opt);
        const auto res = coord.run({make_call("c1", "fx_write", "path", (ws / "a").string()),
                                    make_call("c2", "fx_write", "path", (ws / "b").string())});
        CHECK(res.handled && res.refused);
        CHECK(ran == 0);
        CHECK(res.results[0].find("vetoed") != std::string::npos);
        CHECK(res.results[1].find("journal") != std::string::npos);
    }

    // 2. Handler error envelope NEVER commits.
    {
        const fs::path jr = fresh_dir("err_jr");
        CoordinatorOptions opt;
        opt.enabled = true;
        opt.workspace = ws.string();
        opt.journal_dir = jr.string();
        opt.grants = {CapabilityGrant{"files.write", ws.string(), "operator", 0, 0}};
        ExecutionCoordinator coord(&reg, opt);
        const auto res = coord.run({make_call("c1", "fx_write", "path", (ws / "q.txt").string())});
        CHECK(res.handled && !res.refused);
        CHECK(res.results[0].find("disk quota exceeded") != std::string::npos);
        std::vector<std::string> dirs;
        for (const auto& d : fs::directory_iterator(jr))
            if (d.is_directory()) dirs.push_back(d.path().filename());
        CHECK(dirs.size() == 1);
        if (dirs.size() == 1) {
            const TraceReport tr = correlate((jr / dirs[0]).string(), dirs[0]);
            CHECK(tr.found && tr.operations.size() == 1);
            CHECK(!tr.operations[0].ok);
            CHECK(!tr.operations[0].verified);
            CHECK(tr.operations[0].terminal == "failed");
        }
    }

    // 3. Journal write failure + sync failure on OperationIntent & NodeCommitted.
    {
        ExecutionGraph g;
        g.task.id = make_task_id("fault");
        g.task.workspace = ws.string();
        g.task.acceptance_criteria = {"task:all_committed"};
        g.task.budget = {60000, 1024 * 1024, 1, 0};
        g.task.grants = {CapabilityGrant{"files.write", ws.string(), "operator", 0, 0}};
        NodeSpec n;
        n.id = "n0";
        n.operation.tool = "fx_write";
        n.operation.arguments = core::json_obj();
        core::obj_set(n.operation.arguments, "path", core::json_str((ws / "f.txt").string()));
        n.acceptance_checks = {"result:ok"};
        g.nodes.push_back(n);
        Acceptance acc = accept_graph(g, reg);
        CHECK(acc.ok);

        // Sync failure on OperationIntent -> zero executions!
        {
            JournalOptions jopt;
            jopt.sync_fn = [](int) -> int { return EIO; };
            auto j = Journal::open(fresh_dir("sync_eio"), jopt);
            CHECK(j != nullptr);
            int calls = 0;
            OperationExecutor exec = [&](const OperationSpec&) -> OperationOutcome {
                ++calls;
                OperationOutcome o;
                o.ok = true;
                o.result = core::json_parse_strict(R"({"ok":true})");
                return o;
            };
            Scheduler sched(*acc.graph, j.get(), exec, ScheduleOptions{});
            const TaskState ts = sched.run();
            CHECK(calls == 0);
            CHECK(ts == TaskState::BlockedForOperator);
        }

        // Sync failure on NodeCommitted (3rd sync: intent #1, result #2, commit #3) -> NeedsRecovery!
        {
            int sync_n = 0;
            JournalOptions jopt;
            jopt.sync_fn = [&sync_n](int fd) -> int {
                if (++sync_n >= 3) return EIO;
                return ::fdatasync(fd) == 0 ? 0 : errno;
            };
            auto j = Journal::open(fresh_dir("commit_eio"), jopt);
            CHECK(j != nullptr);
            OperationExecutor exec = [](const OperationSpec&) -> OperationOutcome {
                OperationOutcome o;
                o.ok = true;
                o.dispatch = DispatchStatus::Ok;
                o.tool = ToolStatus::Ok;
                o.result = core::json_parse_strict(R"({"ok":true})");
                return o;
            };
            Scheduler sched(*acc.graph, j.get(), exec, ScheduleOptions{});
            const TaskState ts = sched.run();
            CHECK(ts == TaskState::NeedsRecovery);
            CHECK(sched.node_states()[0] == NodeState::NeedsRecovery);
        }
    }
}

// ============================================================================
// Phase 3: Multi-threaded parallel batch + async cancellation race stress (TSan)
// ============================================================================

static void test_parallel_batch_cancel_race_tsan() {
    const fs::path ws = fresh_dir("tsan_ws");
    const fs::path jr = fresh_dir("tsan_jr");
    ToolRegistry reg;
    std::atomic<int> executed{0};

    ToolEntry e;
    e.name = "read_file";
    e.schema = path_schema();
    e.handler = [&executed](const core::Json& args) {
        executed.fetch_add(1, std::memory_order_relaxed);
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        core::Json o = core::json_obj();
        core::obj_set(o, "ok", core::json_bool(true));
        if (const auto* p = core::json_get(args, "path"); p && p->type == core::Json::Str)
            core::obj_set(o, "path", core::json_str(p->str));
        return core::json_dump(o);
    };
    reg.register_tool(e);

    std::atomic<bool> cancel{false};
    std::vector<core::ToolCall> batch;
    for (int i = 0; i < 8; ++i) {
        batch.push_back(make_call("r" + std::to_string(i), "read_file", "path",
                                  (ws / ("f" + std::to_string(i))).string()));
    }

    CoordinatorOptions opt;
    opt.enabled = true;
    opt.max_parallel = 4;
    opt.workspace = ws.string();
    opt.source_revision = "tsan-rev";
    opt.journal_dir = jr.string();
    opt.external_cancel = &cancel;
    ExecutionCoordinator coord(&reg, opt);

    // Wait until at least one parallel worker has entered the handler, then
    // flip cancellation concurrently while remaining workers are claiming slots.
    std::thread canceller([&cancel, &executed] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (executed.load(std::memory_order_acquire) == 0 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        cancel.store(true, std::memory_order_release);
    });
    const auto res = coord.run(batch);
    canceller.join();

    // Every single call gets exactly one result; no crash, no race, clean journal.
    CHECK(res.handled);
    CHECK(res.results.size() == 8);
    CHECK(executed.load(std::memory_order_acquire) >= 1);
    for (const auto& r : res.results) {
        CHECK(!r.empty());
        const bool is_ok = r.find("\"ok\":true") != std::string::npos;
        const bool is_cancel = r.find("cancelled") != std::string::npos;
        CHECK(is_ok || is_cancel);
    }
}

int main() {
    // Phase 1: fork() probes BEFORE any threads exist (TSan/ASan clean).
    test_crash_injection_sigkill_after_intent();
    test_crash_injection_torn_tail_and_recovery();
    test_cross_process_flock_and_id_uniqueness();
    test_unavailable_isolation_fails_closed();

    // Phase 2: hostile policy/authority/journal/outcome probes.
    test_hostile_grants_and_symlink_attacks();
    test_tripwire_bypass_and_double_fire();
    test_journal_faults_and_error_envelopes();

    // Phase 3: multi-threaded async cancellation stress.
    test_parallel_batch_cancel_race_tsan();

    if (failures == 0) {
        std::cout << "execution_adversarial_test: all checks passed\n";
        return 0;
    }
    std::cerr << "execution_adversarial_test: " << failures << " check(s) failed\n";
    return 1;
}
