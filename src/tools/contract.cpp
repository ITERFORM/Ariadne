// src/tools/contract.cpp — the W3 tool contract: classification, resource
// scopes, and argument validation at the dispatch boundary.
#include "dd/tools/contract.hpp"

#include <cmath>
#include <cstdlib>
#include <filesystem>

namespace dd {
namespace tools {

const char* ToolContract::effect_name(Effect e) {
    switch (e) {
        case Effect::Read: return "read";
        case Effect::WriteFs: return "write_fs";
        case Effect::Process: return "process";
        case Effect::Network: return "network";
        case Effect::ExternalWrite: return "external_write";
        case Effect::Unknown: break;
    }
    return "unknown";
}

const char* ToolContract::retry_name(Retry r) {
    switch (r) {
        case Retry::Safe: return "safe";
        case Retry::Idempotent: return "idempotent";
        case Retry::Once: return "once";
        case Retry::Never: return "never";
        case Retry::Unknown: break;
    }
    return "unknown";
}

const char* ToolContract::parallel_name(Parallel p) {
    switch (p) {
        case Parallel::Safe: return "safe";
        case Parallel::PathScoped: return "path_scoped";
        case Parallel::Exclusive: return "exclusive";
        case Parallel::Unknown: break;
    }
    return "unknown";
}

// ---- resource scopes ----

std::string normalise_path(const std::string& p) {
    if (p.empty()) return p;
    std::string out = p;
    if (out[0] == '~') {
        // HOME set to nothing is not a home: expanding `~` against it would
        // silently rewrite `~/x` to a path under the cwd — a different file
        // than the one the operator named.
        if (const char* h = std::getenv("HOME"); h && *h) out = std::string(h) + out.substr(1);
    }
    std::filesystem::path pp(out);
    if (!pp.is_absolute()) pp = std::filesystem::current_path() / pp;
    return pp.lexically_normal().string();
}

namespace {

bool paths_overlap(const std::string& a, const std::string& b) {
    if (a == b) return true;
    const std::string ap = a + "/";
    const std::string bp = b + "/";
    return ap.rfind(bp, 0) == 0 || bp.rfind(ap, 0) == 0;
}

// The argument keys that carry a filesystem path, across the built-ins.
bool is_path_key(const std::string& k) {
    static const std::vector<std::string> keys{"path", "paths", "file", "files",
                                               "directory", "dir", "cwd", "root"};
    for (const auto& s : keys) if (s == k) return true;
    return false;
}

void collect_paths(const core::Json& v, std::vector<std::string>& out, int depth) {
    if (depth > 4) return;
    if (v.type == core::Json::Obj) {
        for (const auto& [k, sp] : v.obj) {
            if (!sp) continue;
            if (is_path_key(k) && sp->type == core::Json::Str && !sp->str.empty())
                out.push_back(normalise_path(sp->str));
            else
                collect_paths(*sp, out, depth + 1);
        }
    } else if (v.type == core::Json::Arr) {
        for (const auto& sp : v.arr) if (sp) collect_paths(*sp, out, depth + 1);
    }
}

// The host part of a URL: scheme dropped, `user@` dropped, `:port` and the
// path dropped. Two URLs on one host are one resource — the server serialises
// them — while a different host is a different one.
std::string url_host(const std::string& u) {
    std::string h = u;
    const std::size_t sep = h.find("://");
    if (sep != std::string::npos) h = h.substr(sep + 3);
    const std::size_t at = h.rfind('@');
    if (at != std::string::npos) h = h.substr(at + 1);
    const std::size_t slash = h.find('/');
    if (slash != std::string::npos) h = h.substr(0, slash);
    const std::size_t colon = h.find(':');
    if (colon != std::string::npos) h = h.substr(0, colon);
    return h;
}

const core::Json* str_arg(const core::Json& args, const std::vector<const char*>& keys) {
    for (const char* k : keys)
        if (const core::Json* v = core::json_get(args, k); v && v->type == core::Json::Str && !v->str.empty())
            return v;
    return nullptr;
}

}  // anon

ResourceScope resolve_scope(const ToolContract& c, const std::string& name,
                            const std::string& toolset, const core::Json& args) {
    ResourceScope s;
    s.resolved = true;
    if (args.type != core::Json::Obj) return s;

    switch (c.effect) {
        case Effect::Read:
        case Effect::WriteFs:
            collect_paths(args, s.paths, 0);
            break;
        case Effect::Process:
            // A shell command can touch anything, so the program class is all
            // we can name — and the call is exclusive for that reason.
            if (const core::Json* cmd = str_arg(args, {"command", "cmd"})) s.program = cmd->str;
            s.exclusive = true;
            break;
        case Effect::Network:
            if (const core::Json* u = str_arg(args, {"url", "uri", "endpoint"})) s.endpoint = url_host(u->str);
            break;
        case Effect::ExternalWrite:
            // A mutation behind an endpoint is exclusive: the far side may not
            // have taken the first one yet, so nothing may run beside it.
            if (const core::Json* u = str_arg(args, {"url", "uri", "endpoint"})) s.endpoint = url_host(u->str);
            else s.endpoint = "external";
            s.exclusive = true;
            break;
        case Effect::Unknown:
            break;
    }

    // An MCP tool's server is a shared resource even when its arguments name
    // nothing: two calls into one server serialise on that server.
    if (!toolset.empty() && s.endpoint.empty()) s.endpoint = toolset;
    if (s.program.empty() && name == "delegate_task") s.program = "child_agent";
    (void)name;
    return s;
}

bool scopes_conflict(const ResourceScope& a, const ResourceScope& b) {
    if (a.exclusive || b.exclusive) return true;
    for (const auto& pa : a.paths)
        for (const auto& pb : b.paths)
            if (paths_overlap(pa, pb)) return true;
    if (!a.endpoint.empty() && a.endpoint == b.endpoint) return true;
    return false;
}

// ---- built-in inventory ----
//
// The statically registered tools, classified once. Everything else — every MCP
// tool, every harness bridge — is Unknown and stays in legacy mode: it may run,
// but never unattended beside other calls.
ToolContract builtin_contract(const std::string& name) {
    static const std::vector<std::pair<std::string, ToolContract>> table = {
        {"read_file",    {Effect::Read,        Retry::Safe,      Parallel::PathScoped}},
        {"write_file",   {Effect::WriteFs,     Retry::Idempotent, Parallel::PathScoped}},
        {"edit_file",    {Effect::WriteFs,     Retry::Never,     Parallel::PathScoped}},
        {"list_dir",     {Effect::Read,        Retry::Safe,      Parallel::Safe}},
        {"find",         {Effect::Read,        Retry::Safe,      Parallel::Safe}},
        {"view_image",   {Effect::Read,        Retry::Safe,      Parallel::Safe}},
        {"skill_load",   {Effect::Read,        Retry::Safe,      Parallel::Safe}},
        {"skills_list",  {Effect::Read,        Retry::Safe,      Parallel::Safe}},
        {"todo",         {Effect::ExternalWrite, Retry::Idempotent, Parallel::Exclusive}},
        {"run_terminal", {Effect::Process,     Retry::Never,     Parallel::Exclusive}},
        {"job",          {Effect::Process,     Retry::Never,     Parallel::Exclusive}},
        {"delegate_task",{Effect::Process,     Retry::Never,     Parallel::Exclusive}},
    };
    for (const auto& [n, c] : table)
        if (n == name) return c;
    return {};
}

bool is_builtin_tool(const std::string& name) {
    static const std::vector<std::string> names{
        "read_file", "write_file", "edit_file", "list_dir", "find", "view_image",
        "skill_load", "skills_list", "todo", "run_terminal", "job", "delegate_task"};
    for (const auto& n : names) if (n == name) return true;
    return false;
}

// ---- argument validation ----

const core::Json* schema_parameters(const core::Json& schema) {
    if (schema.type != core::Json::Obj) return nullptr;
    if (const core::Json* p = core::json_get(schema, "parameters"); p && p->type == core::Json::Obj) return p;
    // Inline shape: the schema keys sit at the top level, as get_definitions repairs them.
    if (core::json_get(schema, "properties") || core::json_get(schema, "required")) return &schema;
    return nullptr;
}

namespace {

bool type_matches(const std::string& t, const core::Json& v) {
    if (t == "string") return v.type == core::Json::Str;
    if (t == "integer") return v.type == core::Json::Num && std::isfinite(v.num) && v.num == std::floor(v.num);
    if (t == "number") return v.type == core::Json::Num && std::isfinite(v.num);
    if (t == "boolean") return v.type == core::Json::Bool;
    if (t == "array") return v.type == core::Json::Arr;
    if (t == "object") return v.type == core::Json::Obj;
    if (t == "null") return v.type == core::Json::Null;
    return true;   // a type this validator does not know is not ours to enforce
}

const char* type_word(const core::Json& v) {
    switch (v.type) {
        case core::Json::Null: return "null";
        case core::Json::Bool: return "boolean";
        case core::Json::Num: return "number";
        case core::Json::Str: return "string";
        case core::Json::Arr: return "array";
        case core::Json::Obj: return "object";
    }
    return "value";
}

bool same_json(const core::Json& a, const core::Json& b) {
    return core::json_dump(a) == core::json_dump(b);
}

void check(const core::Json& sch, const core::Json& v, const std::string& at,
           std::vector<ArgError>& out, int depth) {
    if (sch.type != core::Json::Obj || depth > 16) return;

    if (const core::Json* t = core::json_get(sch, "type")) {
        if (t->type == core::Json::Str) {
            if (!type_matches(t->str, v))
                out.push_back({at, std::string("expected ") + t->str + ", got " + type_word(v)});
        } else if (t->type == core::Json::Arr) {
            bool ok = false;
            for (const auto& e : t->arr)
                if (e && e->type == core::Json::Str && type_matches(e->str, v)) { ok = true; break; }
            if (!ok) {
                std::string want;
                for (const auto& e : t->arr)
                    if (e && e->type == core::Json::Str) { if (!want.empty()) want += " or "; want += e->str; }
                out.push_back({at, "expected " + want + ", got " + type_word(v)});
            }
        }
    }

    if (const core::Json* en = core::json_get(sch, "enum"); en && en->type == core::Json::Arr && !en->arr.empty()) {
        bool ok = false;
        for (const auto& e : en->arr) if (e && same_json(*e, v)) { ok = true; break; }
        if (!ok) out.push_back({at, "value is not one of the allowed choices"});
    }

    if (v.type == core::Json::Obj) {
        const core::Json* props = core::json_get(sch, "properties");
        if (const core::Json* req = core::json_get(sch, "required"); req && req->type == core::Json::Arr) {
            for (const auto& r : req->arr) {
                if (!r || r->type != core::Json::Str || r->str.empty()) continue;
                if (!core::json_get(v, r->str.c_str()))
                    out.push_back({at == "$" ? r->str : at + "." + r->str, "missing required argument"});
            }
        }
        if (props && props->type == core::Json::Obj) {
            const core::Json* addl = core::json_get(sch, "additionalProperties");
            const bool forbid = addl && addl->type == core::Json::Bool && !addl->b;
            for (const auto& [k, sp] : v.obj) {
                if (!sp) continue;
                const core::Json* sub = core::json_get(*props, k.c_str());
                const std::string where = at == "$" ? k : at + "." + k;
                if (sub) check(*sub, *sp, where, out, depth + 1);
                else if (forbid) out.push_back({where, "unknown argument"});
            }
        }
    } else if (v.type == core::Json::Arr) {
        if (const core::Json* items = core::json_get(sch, "items"); items && items->type == core::Json::Obj) {
            for (std::size_t i = 0; i < v.arr.size(); ++i)
                if (v.arr[i]) check(*items, *v.arr[i], at + "[" + std::to_string(i) + "]", out, depth + 1);
        }
    }
}

}  // anon

std::vector<ArgError> validate_arguments(const core::Json& parameters, const core::Json& args) {
    std::vector<ArgError> out;
    const core::Json* sch = &parameters;
    if (sch->type != core::Json::Obj) return out;
    if (args.type != core::Json::Obj) {
        // A schema that declares arguments cannot be satisfied by a non-object.
        if (core::json_get(*sch, "properties") || core::json_get(*sch, "required"))
            out.push_back({"$", "arguments are not a JSON object"});
        return out;
    }
    check(*sch, args, "$", out, 0);
    return out;
}

std::string arg_error_json(const std::string& tool, const std::vector<ArgError>& errs) {
    // Nothing to report: an empty error list is not an error. The caller must
    // not ask for this shape with no findings.
    if (errs.empty()) return core::json_dump(core::json_obj());
    std::string msg = "Invalid arguments for " + tool + ":";
    for (std::size_t i = 0; i < errs.size() && i < 4; ++i)
        msg += " " + errs[i].at + ": " + errs[i].message + ";";
    if (errs.size() > 4) msg += " (and " + std::to_string(errs.size() - 4) + " more)";
    if (msg.back() == ';') msg.pop_back();
    core::Json j = core::json_obj();
    core::obj_set(j, "error", core::json_str(msg));
    return core::json_dump(j);
}

}  // namespace tools
}  // namespace dd