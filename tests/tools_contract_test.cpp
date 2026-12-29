// tests/tools_contract_test.cpp — W3: contract metadata, dispatch validation,
// resource scopes. The gate: malformed arguments never reach a handler, and
// unclassified side effects never enter supervised mode.
#include "dd/tools/contract.hpp"
#include "dd/tools/registry.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

using namespace dd::tools;
using dd::core::Json;
namespace core = dd::core;

// Json is built with the mutating builders; these keep the literals readable.
static core::Json mk_obj(std::initializer_list<std::pair<const char*, core::Json>> kv) {
    core::Json o = core::json_obj();
    for (const auto& e : kv) core::obj_set(o, e.first, e.second);
    return o;
}
static core::Json mk_arr(std::initializer_list<core::Json> es) {
    core::Json a = core::json_arr();
    for (const auto& e : es) core::arr_push(a, e);
    return a;
}

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { ++failures; std::cerr << "FAIL: " #cond "\n"; } } while (0)

static Json schema_of(const char* params_json) {
    return mk_obj({{"description", core::json_str("d")}, {"parameters", core::json_parse_strict(params_json)}});
}

static int test_classification() {
    CHECK(!is_builtin_tool("srv_read"));
    CHECK(!is_builtin_tool(""));
    CHECK(is_builtin_tool("read_file"));
    CHECK(is_builtin_tool("run_terminal"));

    CHECK(builtin_contract("read_file").effect == Effect::Read);
    CHECK(builtin_contract("read_file").parallel == Parallel::PathScoped);
    CHECK(builtin_contract("write_file").effect == Effect::WriteFs);
    CHECK(builtin_contract("edit_file").retry == Retry::Never);
    CHECK(builtin_contract("run_terminal").parallel == Parallel::Exclusive);
    CHECK(builtin_contract("todo").effect == Effect::ExternalWrite);
    // Unknown names are Unknown in every axis: legacy mode.
    const ToolContract u = builtin_contract("srv_read");
    CHECK(u.effect == Effect::Unknown);
    CHECK(u.retry == Retry::Unknown);
    CHECK(u.parallel == Parallel::Unknown);
    CHECK(!u.classified());
    CHECK(!u.supervised_ok());
    CHECK(!u.mutates());
    // Reads are not supervised-eligible until every axis is known.
    CHECK(builtin_contract("read_file").supervised_ok());
    CHECK(!builtin_contract("read_file").mutates());
    CHECK(builtin_contract("write_file").mutates());

    // The names are reported, not invented.
    CHECK(std::string(ToolContract::effect_name(Effect::WriteFs)) == "write_fs");
    CHECK(std::string(ToolContract::retry_name(Retry::Idempotent)) == "idempotent");
    CHECK(std::string(ToolContract::parallel_name(Parallel::PathScoped)) == "path_scoped");
    return 0;
}

static int test_registry_classification() {
    ToolRegistry reg;
    ToolEntry rf;
    rf.name = "read_file";
    rf.handler = [](const Json&) { return std::string("ok"); };
    reg.register_tool(rf);
    // A built-in name registered without a contract is classified from the inventory.
    CHECK(reg.contract_of("read_file").effect == Effect::Read);
    CHECK(reg.supervised_allowed("read_file"));

    // A toolset is an availability bucket, not an origin: a delegate child
    // registers read_file under "file" and run_terminal under "terminal", and
    // those are built-ins too. They must still be classified.
    ToolEntry child;
    child.name = "read_file";
    child.toolset = "file";
    child.handler = [](const Json&) { return std::string("ok"); };
    ToolRegistry reg_child;
    reg_child.register_tool(child);
    CHECK(reg_child.contract_of("read_file").effect == Effect::Read);
    CHECK(reg_child.supervised_allowed("read_file"));

    // A name the inventory does not know keeps its Unknown: every MCP tool.
    ToolEntry mcp;
    mcp.name = "srv_read";
    mcp.toolset = "srv";
    mcp.handler = [](const Json&) { return std::string("ok"); };
    reg.register_tool(mcp);
    CHECK(reg.contract_of("srv_read").effect == Effect::Unknown);
    CHECK(!reg.supervised_allowed("srv_read"));

    // A registration that declares its own contract is not overwritten.
    ToolContract own;
    own.effect = Effect::Network;
    own.retry = Retry::Once;
    own.parallel = Parallel::Exclusive;
    ToolEntry custom;
    custom.name = "read_file";
    custom.contract = own;
    custom.handler = [](const Json&) { return std::string("ok"); };
    ToolRegistry reg2;
    reg2.register_tool(custom);
    CHECK(reg2.contract_of("read_file").effect == Effect::Network);
    CHECK(reg2.contract_of("read_file").retry == Retry::Once);

    // Unknown names have no contract at all.
    CHECK(reg.contract_of("nope").effect == Effect::Unknown);
    CHECK(!reg.supervised_allowed("nope"));
    return 0;
}

static int test_dispatch_validation() {
    ToolRegistry reg;
    int reached = 0;
    ToolEntry wf;
    wf.name = "write_file";
    wf.schema = schema_of("{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},"
                          "\"content\":{\"type\":\"string\"}},\"required\":[\"path\",\"content\"]}");
    wf.handler = [&](const Json&) { ++reached; return std::string("stored"); };
    reg.register_tool(wf);

    // Malformed arguments stop at the boundary and never reach the handler.
    std::string r = reg.dispatch("write_file", mk_obj({{"path", core::json_str("/a")}}));
    CHECK(reached == 0);
    CHECK(r.find("Invalid arguments") != std::string::npos);
    CHECK(r.find("write_file") != std::string::npos);
    CHECK(r.find("content") != std::string::npos);

    // Wrong type.
    r = reg.dispatch("write_file",
                     mk_obj({{"path", core::json_str("/a")}, {"content", core::json_num(7)}}));
    CHECK(reached == 0);
    CHECK(r.find("Invalid arguments") != std::string::npos);

    // Correct arguments do reach it.
    r = reg.dispatch("write_file",
                     mk_obj({{"path", core::json_str("/a")}, {"content", core::json_str("hi")}}));
    CHECK(reached == 1);
    CHECK(r == "stored");

    // A tool with no schema is not gated: the handler decides.
    ToolEntry loose;
    loose.name = "loose";
    loose.handler = [](const Json&) { return std::string("ok"); };
    reg.register_tool(loose);
    CHECK(reg.dispatch("loose", mk_obj({{"anything", core::json_num(1)}})) == "ok");

    // Unknown tool: the registry's own answer, not a contract error.
    CHECK(reg.dispatch("no_such_tool", Json{}).find("no_such_tool") != std::string::npos);
    return 0;
}

static int test_validation_rules() {
    // required + types
    const Json sch = core::json_parse_strict(
        "{\"type\":\"object\",\"properties\":{\"n\":{\"type\":\"integer\"},"
        "\"s\":{\"type\":\"string\"},\"e\":{\"type\":\"string\",\"enum\":[\"a\",\"b\"]}},"
        "\"required\":[\"n\"]}");
    Json ok = mk_obj({{"n", core::json_num(1)}, {"s", core::json_str("x")}, {"e", core::json_str("b")}});
    CHECK(validate_arguments(sch, ok).empty());

    Json missing = mk_obj({{"s", core::json_str("x")}});
    CHECK(validate_arguments(sch, missing).size() == 1);

    Json wrong = mk_obj({{"n", core::json_str("no")}});
    CHECK(validate_arguments(sch, wrong).size() == 1);

    Json bad_enum = mk_obj({{"n", core::json_num(1)}, {"e", core::json_str("c")}});
    CHECK(validate_arguments(sch, bad_enum).size() == 1);

    // Non-object arguments against an object schema.
    CHECK(validate_arguments(sch, core::json_str("x")).size() == 1);

    // No schema: nothing to enforce.
    CHECK(validate_arguments(Json{}, core::json_str("x")).empty());

    // additionalProperties: false rejects unknown keys; absent means allow.
    const Json strict = core::json_parse_strict(
        "{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"string\"}},"
        "\"additionalProperties\":false}");
    // The same extra key: rejected under `additionalProperties: false`, allowed
    // when the schema says nothing about unknown keys.
    Json extra = mk_obj({{"a", core::json_str("x")}, {"b", core::json_num(1)}});
    CHECK(validate_arguments(strict, extra).size() == 1);
    Json loose = mk_obj({{"a", core::json_str("x")}});
    CHECK(validate_arguments(strict, loose).empty());

    // Nested objects and array items recurse.
    const Json nested = core::json_parse_strict(
        "{\"type\":\"object\",\"properties\":{\"o\":{\"type\":\"object\","
        "\"properties\":{\"p\":{\"type\":\"string\"}}},\"l\":{\"type\":\"array\","
        "\"items\":{\"type\":\"integer\"}}}}");
    Json bad = mk_obj({{"o", mk_obj({{"p", core::json_num(1)}})}, {"l", mk_arr({core::json_num(1), core::json_str("x")})}});
    CHECK(validate_arguments(nested, bad).size() == 2);

    // An inline schema (no `parameters` wrapper) still validates.
    const Json inline_sch = core::json_parse_strict(
        "{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"string\"}},\"required\":[\"a\"]}");
    CHECK(validate_arguments(inline_sch, core::json_obj()).size() == 1);
    return 0;
}

static int test_scopes() {
    ToolContract rd; rd.effect = Effect::Read; rd.retry = Retry::Safe; rd.parallel = Parallel::PathScoped;
    ToolContract wr; wr.effect = Effect::WriteFs; wr.retry = Retry::Idempotent; wr.parallel = Parallel::PathScoped;
    ToolContract sh; sh.effect = Effect::Process; sh.retry = Retry::Never; sh.parallel = Parallel::Exclusive;
    ToolContract net; net.effect = Effect::Network; net.retry = Retry::Safe; net.parallel = Parallel::Safe;

    Json a = mk_obj({{"path", core::json_str("/tmp/x/f1")}});
    ResourceScope s1 = resolve_scope(rd, "read_file", "", a);
    CHECK(s1.resolved);
    CHECK(s1.paths.size() == 1);
    CHECK(s1.paths[0] == "/tmp/x/f1");

    // Relative paths resolve against the cwd, so two calls to the same relative
    // file conflict.
    Json rel = mk_obj({{"path", core::json_str("out.txt")}});
    ResourceScope r1 = resolve_scope(rd, "read_file", "", rel);
    ResourceScope r2 = resolve_scope(rd, "read_file", "", rel);
    CHECK(scopes_conflict(r1, r2));

    // Ancestor and descendant conflict; siblings do not.
    Json dir = mk_obj({{"path", core::json_str("/tmp/x")}});
    Json sib = mk_obj({{"path", core::json_str("/tmp/y")}});
    ResourceScope sd = resolve_scope(rd, "read_file", "", dir);
    ResourceScope sf = resolve_scope(rd, "read_file", "", a);
    ResourceScope ss = resolve_scope(rd, "read_file", "", sib);
    CHECK(scopes_conflict(sd, sf));
    CHECK(!scopes_conflict(sd, ss));
    CHECK(!scopes_conflict(sf, ss));

    // A read of a file and a write of the same file conflict.
    CHECK(scopes_conflict(s1, resolve_scope(wr, "write_file", "", a)));

    // The shell owns the machine: exclusive conflicts with everything.
    Json cmd = mk_obj({{"command", core::json_str("ls; rm -rf x")}});
    ResourceScope proc = resolve_scope(sh, "run_terminal", "", cmd);
    CHECK(proc.exclusive);
    // The program is the whole command line, not its first word: splitting it
    // would name something narrower than the resource the call actually takes.
    CHECK(proc.program == "ls; rm -rf x");
    CHECK(scopes_conflict(proc, s1));
    CHECK(scopes_conflict(s1, proc));

    // Network: the endpoint is the host. Two URLs on one host are one resource;
    // a different host is a different one.
    Json u1 = mk_obj({{"url", core::json_str("https://example.com/a")}});
    Json u2 = mk_obj({{"url", core::json_str("https://example.com/b")}});
    Json u3 = mk_obj({{"url", core::json_str("https://other.org/a")}});
    ResourceScope n1 = resolve_scope(net, "web_fetch", "", u1);
    ResourceScope n2 = resolve_scope(net, "web_fetch", "", u2);
    ResourceScope n3 = resolve_scope(net, "web_fetch", "", u3);
    CHECK(n1.endpoint == "example.com");
    CHECK(scopes_conflict(n1, n2));
    CHECK(!scopes_conflict(n1, n3));

    // An MCP tool is a shared resource: two calls to one server conflict.
    ResourceScope m1 = resolve_scope(rd, "srv_read", "srv", a);
    ResourceScope m2 = resolve_scope(rd, "srv_read", "srv", sib);
    CHECK(m1.endpoint == "srv");
    CHECK(scopes_conflict(m1, m2));

    // A path-scoped tool that named no path resolved nothing.
    Json empty = core::json_obj();
    ResourceScope none = resolve_scope(rd, "read_file", "", empty);
    CHECK(none.paths.empty());

    // Path overlap is lexical: a symlinked alias is not detected, and that is
    // the honest limit of name-based scoping.
    CHECK(normalise_path("/tmp/./x//f1") == "/tmp/x/f1");
    CHECK(normalise_path("/tmp/x/../x/f1") == "/tmp/x/f1");
    return 0;
}

static int test_error_shape() {
    const Json sch = core::json_parse_strict(
        "{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"string\"}},"
        "\"required\":[\"a\",\"b\",\"c\",\"d\",\"e\",\"f\"]}");
    auto errs = validate_arguments(sch, core::json_obj());
    CHECK(errs.size() == 6);
    const std::string out = arg_error_json("write_file", errs);
    CHECK(out.find("write_file") != std::string::npos);
    // The report is capped so a bad call cannot flood the transcript.
    CHECK(out.find("more") != std::string::npos);
    CHECK(arg_error_json("x", {}).find("Invalid arguments") == std::string::npos);
    return 0;
}

int main() {
    test_classification();
    test_registry_classification();
    test_dispatch_validation();
    test_validation_rules();
    test_scopes();
    test_error_shape();
    if (failures == 0) std::cout << "all tool-contract tests passed\n";
    return failures == 0 ? 0 : 1;
}