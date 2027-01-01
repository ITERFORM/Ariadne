// W4 — proposal parsing and graph acceptance. See include/dd/execution/validate.hpp.
#include "dd/execution/validate.hpp"
#include "dd/execution/verifier.hpp"

#include <algorithm>
#include <deque>
#include <filesystem>
#include <map>
#include <set>

namespace dd {
namespace execution {

std::vector<std::string> required_capabilities_for(tools::Effect effect) {
    switch (effect) {
        case tools::Effect::Read: return {};
        case tools::Effect::WriteFs: return {"files.write"};
        case tools::Effect::Process: return {"process.spawn"};
        case tools::Effect::Network: return {"network.read"};
        case tools::Effect::ExternalWrite: return {"ext.write"};
        case tools::Effect::Unknown: break;
    }
    return {};
}

namespace {

// ---- limits ----
constexpr std::size_t kMaxNodes = 64;
constexpr std::size_t kMaxEdges = 256;
constexpr std::size_t kMaxDepth = 32;
constexpr std::size_t kMaxIdLen = 128;
constexpr std::size_t kMaxTextLen = 4096;
constexpr std::size_t kMaxArgBytes = 64 * 1024;
constexpr std::size_t kMaxStringsPerList = 256;
constexpr std::size_t kMaxGrants = 64;
constexpr std::size_t kMaxChecksPerNode = 64;
constexpr std::size_t kMaxRevisionLen = 128;
constexpr std::uint64_t kMaxWallMs = 3600000;  // one hour per task
constexpr std::uint64_t kMaxOutputBytes = 64ull * 1024 * 1024;
constexpr std::uint32_t kMaxParallel = 64;
constexpr std::uint32_t kMaxRetries = 16;

// ---- parser helpers ----
// The parser shapes data only; the limits here are sanity bounds on what a
// model may hand over, not the acceptance policy (that is accept_graph).
constexpr std::size_t kParseMaxText = 65536;
constexpr std::size_t kParseMaxArray = 4096;

const core::Json* obj_get(const core::Json& o, const char* k) {
    return o.type == core::Json::Obj ? core::json_get(o, k) : nullptr;
}

bool as_str_field(const core::Json* v, std::string& out, const char* what,
                  std::vector<std::string>& errors) {
    if (!v) {
        errors.push_back(std::string(what) + ": missing");
        return false;
    }
    if (v->type != core::Json::Str) {
        errors.push_back(std::string(what) + ": not a string");
        return false;
    }
    if (v->str.size() > kParseMaxText) {
        errors.push_back(std::string(what) + ": absurd length");
        return false;
    }
    out = v->str;
    return true;
}

bool as_u64_field(const core::Json* v, std::uint64_t& out, const char* what,
                  std::vector<std::string>& errors) {
    if (!v) {
        errors.push_back(std::string(what) + ": missing");
        return false;
    }
    if (v->type != core::Json::Num) {
        errors.push_back(std::string(what) + ": not a number");
        return false;
    }
    const double d = v->num;
    if (!(d >= 0.0) || d > 9007199254740991.0) {
        errors.push_back(std::string(what) + ": out of range");
        return false;
    }
    out = static_cast<std::uint64_t>(d);
    return true;
}

std::vector<std::string> as_str_array(const core::Json* v, const char* what,
                                      std::vector<std::string>& errors) {
    std::vector<std::string> out;
    if (!v) return out;
    if (v->type != core::Json::Arr) {
        errors.push_back(std::string(what) + ": not an array");
        return out;
    }
    if (v->arr.size() > kParseMaxArray) {
        errors.push_back(std::string(what) + ": too many elements");
        return out;
    }
    for (const auto& e : v->arr) {
        std::string s;
        if (!e || e->type != core::Json::Str || e->str.size() > kParseMaxText) {
            errors.push_back(std::string(what) + ": element is not a bounded string");
            return {};
        }
        out.push_back(e->str);
    }
    return out;
}

// ---- graph analysis ----

// Three-colour DFS. Returns true if a cycle is reachable from `start`;
// `cycle_node` receives one node on it.
bool find_cycle(const std::vector<std::vector<std::size_t>>& adj, std::size_t start,
                std::vector<int>& color, std::size_t& cycle_node) {
    color[start] = 1;
    for (const std::size_t next : adj[start]) {
        if (color[next] == 1) {
            cycle_node = next;
            return true;
        }
        if (color[next] == 0 && find_cycle(adj, next, color, cycle_node)) return true;
    }
    color[start] = 2;
    return false;
}

// Longest chain starting at i (nodes only), memoised. Call only on acyclic
// graphs; recursion depth is bounded by the node count, which is bounded.
std::size_t chain_depth(const std::vector<std::vector<std::size_t>>& adj, std::size_t i,
                        std::vector<int>& memo) {
    if (memo[i] >= 0) return static_cast<std::size_t>(memo[i]);
    std::size_t best = 1;
    for (const std::size_t d : adj[i]) best = std::max(best, 1 + chain_depth(adj, d, memo));
    memo[i] = static_cast<int>(best);
    return best;
}

// Can `to` be reached from `from` by following dependency edges?
bool reaches(const std::vector<std::vector<std::size_t>>& adj, std::size_t from,
             std::size_t to) {
    std::vector<char> seen(adj.size(), 0);
    std::vector<std::size_t> stack{from};
    seen[from] = 1;
    while (!stack.empty()) {
        const std::size_t cur = stack.back();
        stack.pop_back();
        if (cur == to) return true;
        for (const std::size_t next : adj[cur])
            if (!seen[next]) {
                seen[next] = 1;
                stack.push_back(next);
            }
    }
    return false;
}

bool grant_covers(const CapabilityGrant& grant, const std::string& capability,
                  std::uint64_t now_ns) {
    if (grant.expires_at_ns != 0 && now_ns != 0 && now_ns >= grant.expires_at_ns) return false;
    if (grant.capability == capability) return true;
    // A profiled grant covers the bare capability: "process.spawn:sandboxed"
    // covers "process.spawn".
    const std::string prefix = capability + ":";
    return grant.capability.size() > prefix.size() &&
           grant.capability.compare(0, prefix.size(), prefix) == 0;
}

// Symlink-aware containment path resolver. Unlike lexically_normal() or
// weakly_canonical(), this resolves every symlink component — including
// dangling symlinks — so `/ws/link/newfile` where `/ws/link -> /etc/missing`
// resolves to `/etc/missing/newfile` instead of appearing inside `/ws`.
// Returns empty string on symlink loop or error (caller fails closed).
std::string canonical_containment_path(const std::string& raw) {
    const std::string norm = tools::normalise_path(raw);
    if (norm.empty() || norm[0] != '/') return {};

    namespace fs = std::filesystem;
    std::deque<std::string> pending;
    for (const auto& part : fs::path(norm)) {
        const std::string s = part.string();
        if (s.empty() || s == "/" || s == ".") continue;
        pending.push_back(s);
    }

    fs::path resolved("/");
    int hops = 0;
    constexpr int kMaxSymlinkHops = 40;
    while (!pending.empty()) {
        std::string comp = std::move(pending.front());
        pending.pop_front();
        if (comp.empty() || comp == ".") continue;
        if (comp == "..") {
            if (resolved != "/") resolved = resolved.parent_path();
            if (resolved.empty()) resolved = "/";
            continue;
        }
        const fs::path cand = resolved / comp;
        std::error_code ec;
        const fs::file_status st = fs::symlink_status(cand, ec);
        if (!ec && fs::is_symlink(st)) {
            if (++hops > kMaxSymlinkHops) return {};
            const fs::path target = fs::read_symlink(cand, ec);
            if (ec) return {};
            std::vector<std::string> target_parts;
            for (const auto& tp : target) {
                const std::string ts = tp.string();
                if (ts.empty() || ts == "/" || ts == ".") continue;
                target_parts.push_back(ts);
            }
            if (target.is_absolute()) resolved = "/";
            for (auto it = target_parts.rbegin(); it != target_parts.rend(); ++it)
                pending.push_front(std::move(*it));
            continue;
        }
        resolved = cand;
    }

    std::string out = resolved.lexically_normal().string();
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

// Is `p` the same as, or inside, directory `d`? Both are canonicalised
// absolute paths; the caller has already excluded the "*" wildcard.
bool path_under(const std::string& p, const std::string& d) {
    if (p.empty() || d.empty()) return false;
    if (d == "/") return p[0] == '/';
    if (p == d) return true;
    return p.size() > d.size() && p.compare(0, d.size(), d) == 0 && p[d.size()] == '/';
}

bool endpoint_matches(const std::string& endpoint, const std::string& scope_pattern) {
    if (endpoint.empty() || scope_pattern.empty()) return false;
    if (endpoint == scope_pattern) return true;
    if (scope_pattern.size() > 2 && scope_pattern[0] == '*' && scope_pattern[1] == '.') {
        const std::string suffix = scope_pattern.substr(1);  // ".example.com"
        return endpoint.size() > suffix.size() &&
               endpoint.compare(endpoint.size() - suffix.size(), suffix.size(), suffix) == 0;
    }
    return false;
}

bool capability_is(const std::string& cap, const char* base) {
    const std::size_t n = std::char_traits<char>::length(base);
    if (cap == base) return true;
    return cap.size() > n && cap.compare(0, n, base) == 0 && cap[n] == ':';
}

// W12: strict resource-scope containment. Empty fails closed; explicit "*"
// authorizes any resource. Path-scoped grants resolve symlinks and fail closed
// when a path-requiring operation resolves no paths. Endpoint and process
// scopes enforce matching endpoints or workspace/program containment.
bool scope_covers(const CapabilityGrant& grant, const std::string& capability,
                  const tools::ResourceScope& scope, const std::string& workspace) {
    if (grant.resource_scope.empty()) return false;
    if (grant.resource_scope == "*") return true;

    if (capability_is(capability, "files.write") || capability_is(capability, "files.read")) {
        if (!scope.resolved || scope.paths.empty()) return false;
        const std::string root = canonical_containment_path(grant.resource_scope);
        if (root.empty()) return false;
        for (const auto& p : scope.paths) {
            const std::string cp = canonical_containment_path(p);
            if (!path_under(cp, root)) return false;
        }
        return true;
    }

    if (capability_is(capability, "network.read") || capability_is(capability, "ext.write")) {
        return endpoint_matches(scope.endpoint, grant.resource_scope);
    }

    if (capability_is(capability, "process.spawn")) {
        const bool scope_is_path =
            grant.resource_scope[0] == '/' || grant.resource_scope[0] == '~' ||
            grant.resource_scope.find('/') != std::string::npos;
        if (scope_is_path) {
            const std::string root = canonical_containment_path(grant.resource_scope);
            if (root.empty()) return false;
            if (workspace.empty() && scope.paths.empty()) return false;
            if (!workspace.empty() &&
                !path_under(canonical_containment_path(workspace), root))
                return false;
            for (const auto& p : scope.paths) {
                if (!path_under(canonical_containment_path(p), root)) return false;
            }
            return true;
        }
        return !scope.program.empty() && scope.program == grant.resource_scope;
    }

    // Unknown capability family with a non-wildcard scope: fail closed.
    return false;
}

}  // anon

bool is_trusted_issuer(const std::string& issuer) {
    return issuer == "operator" || issuer == "local_policy" || issuer == "parent_task";
}

bool grant_authorizes(const CapabilityGrant& grant, const std::string& capability,
                      const tools::ResourceScope& scope, std::uint64_t now_ns,
                      const std::string& workspace) {
    return is_trusted_issuer(grant.issuer) && grant_covers(grant, capability, now_ns) &&
           scope_covers(grant, capability, scope, workspace);
}

ExecutionGraph parse_proposal(const core::Json& proposal, std::vector<std::string>& errors) {
    ExecutionGraph g;
    g.model_proposal = true;
    if (proposal.type != core::Json::Obj) {
        errors.push_back("proposal: root is not an object");
        return g;
    }
    const core::Json* task_v = obj_get(proposal, "task");
    if (!task_v || task_v->type != core::Json::Obj) {
        errors.push_back("task: missing or not an object");
        return g;
    }
    std::string s;
    if (const core::Json* id = obj_get(*task_v, "id")) {
        if (!as_str_field(id, g.task.id, "task.id", errors)) return g;
    }
    if (const core::Json* v = obj_get(*task_v, "workspace")) {
        if (!as_str_field(v, s, "task.workspace", errors)) return g;
        g.task.workspace = s;
    }
    if (const core::Json* v = obj_get(*task_v, "requested_outcome")) {
        if (!as_str_field(v, s, "task.requested_outcome", errors)) return g;
        g.task.requested_outcome = s;
    }
    if (const core::Json* v = obj_get(*task_v, "source_revision")) {
        if (!as_str_field(v, s, "task.source_revision", errors)) return g;
        g.task.source_revision = s;
    }
    g.task.constraints = as_str_array(obj_get(*task_v, "constraints"), "task.constraints", errors);
    if (!errors.empty()) return g;
    g.task.acceptance_criteria =
        as_str_array(obj_get(*task_v, "acceptance_criteria"), "task.acceptance_criteria", errors);
    if (!errors.empty()) return g;
    g.task.inputs = as_str_array(obj_get(*task_v, "inputs"), "task.inputs", errors);
    if (!errors.empty()) return g;

    if (const core::Json* bv = obj_get(*task_v, "budget")) {
        if (bv->type != core::Json::Obj) {
            errors.push_back("task.budget: not an object");
            return g;
        }
        if (const core::Json* v = obj_get(*bv, "wall_ms")) {
            if (!as_u64_field(v, g.task.budget.wall_ms, "task.budget.wall_ms", errors)) return g;
        }
        if (const core::Json* v = obj_get(*bv, "max_output_bytes")) {
            if (!as_u64_field(v, g.task.budget.max_output_bytes, "task.budget.max_output_bytes",
                              errors))
                return g;
        }
        std::uint64_t par = 0, ret = 0;
        if (const core::Json* v = obj_get(*bv, "max_parallel")) {
            if (!as_u64_field(v, par, "task.budget.max_parallel", errors)) return g;
            if (par > 0xFFFFFFFFull) {
                errors.push_back("task.budget.max_parallel: out of range");
                return g;
            }
            g.task.budget.max_parallel = static_cast<std::uint32_t>(par);
        }
        if (const core::Json* v = obj_get(*bv, "max_retries")) {
            if (!as_u64_field(v, ret, "task.budget.max_retries", errors)) return g;
            if (ret > 0xFFFFFFFFull) {
                errors.push_back("task.budget.max_retries: out of range");
                return g;
            }
            g.task.budget.max_retries = static_cast<std::uint32_t>(ret);
        }
    }

    // W12/W17: a model proposal can NEVER author capability grants (masterplan
    // §0.2, §6.1). A proposal carrying `task.grants` is a validation error:
    // trusted grants are attached by the policy authority after parsing, never
    // by the model. (W12 stripped the field silently; W17 rejects it outright so
    // the tool schema and the parser agree that grants are not a proposal
    // field — a model that tries to mint its own authority is told so.)
    if (obj_get(*task_v, "grants")) {
        errors.push_back(
            "task.grants: proposals may not carry grants; trusted grants are "
            "attached runtime-side");
        return g;
    }

    const core::Json* nodes_v = obj_get(proposal, "nodes");
    if (!nodes_v || nodes_v->type != core::Json::Arr) {
        errors.push_back("nodes: missing or not an array");
        return g;
    }
    if (nodes_v->arr.size() > kParseMaxArray) {
        errors.push_back("nodes: too many elements");
        return g;
    }
    for (const auto& nv : nodes_v->arr) {
        if (!nv || nv->type != core::Json::Obj) {
            errors.push_back("nodes[]: not an object");
            return g;
        }
        NodeSpec node;
        if (!as_str_field(obj_get(*nv, "id"), s, "nodes[].id", errors)) return g;
        node.id = s;
        node.depends_on = as_str_array(obj_get(*nv, "depends_on"), "nodes[].depends_on", errors);
        if (!errors.empty()) return g;
        if (!as_str_field(obj_get(*nv, "tool"), s, "nodes[].tool", errors)) return g;
        node.operation.tool = s;
        if (const core::Json* av = obj_get(*nv, "arguments")) node.operation.arguments = *av;
        node.operation.inputs = as_str_array(obj_get(*nv, "inputs"), "nodes[].inputs", errors);
        if (!errors.empty()) return g;
        node.acceptance_checks =
            as_str_array(obj_get(*nv, "acceptance_checks"), "nodes[].acceptance_checks", errors);
        if (!errors.empty()) return g;
        if (const core::Json* bv = obj_get(*nv, "budget")) {
            if (bv->type != core::Json::Obj) {
                errors.push_back("nodes[].budget: not an object");
                return g;
            }
            if (const core::Json* v = obj_get(*bv, "wall_ms")) {
                if (!as_u64_field(v, node.budget.wall_ms, "nodes[].budget.wall_ms", errors))
                    return g;
            }
            if (const core::Json* v = obj_get(*bv, "max_output_bytes")) {
                if (!as_u64_field(v, node.budget.max_output_bytes,
                                  "nodes[].budget.max_output_bytes", errors))
                    return g;
            }
            std::uint64_t par = 0, ret = 0;
            if (const core::Json* v = obj_get(*bv, "max_parallel")) {
                if (!as_u64_field(v, par, "nodes[].budget.max_parallel", errors)) return g;
                if (par > 0xFFFFFFFFull) {
                    errors.push_back("nodes[].budget.max_parallel: out of range");
                    return g;
                }
                node.budget.max_parallel = static_cast<std::uint32_t>(par);
            }
            if (const core::Json* v = obj_get(*bv, "max_retries")) {
                if (!as_u64_field(v, ret, "nodes[].budget.max_retries", errors)) return g;
                if (ret > 0xFFFFFFFFull) {
                    errors.push_back("nodes[].budget.max_retries: out of range");
                    return g;
                }
                node.budget.max_retries = static_cast<std::uint32_t>(ret);
            }
        }
        if (const core::Json* v = obj_get(*nv, "verification")) {
            if (v->type != core::Json::Bool) {
                errors.push_back("nodes[].verification: not a boolean");
                return g;
            }
            node.verification = v->b;
        }
        if (const core::Json* v = obj_get(*nv, "replaces")) {
            if (!as_str_field(v, node.replaces, "nodes[].replaces", errors)) return g;
        }
        g.nodes.push_back(node);
    }

    if (const core::Json* v = obj_get(proposal, "revision")) {
        if (!as_str_field(v, s, "revision", errors)) return g;
        g.revision = s;
    }
    // W17 (Phase 3): resume_task_id ties this revision to an existing task
    // run. The coordinator reconstructs committed nodes from the journal under
    // this id. Bounded like a task id.
    if (const core::Json* v = obj_get(proposal, "resume_task_id")) {
        if (!as_str_field(v, s, "resume_task_id", errors)) return g;
        if (s.size() > kMaxIdLen) {
            errors.push_back("resume_task_id exceeds " + std::to_string(kMaxIdLen) + " bytes");
            return g;
        }
        g.resume_task_id = s;
    }
    return g;
}

ProposalKeys proposal_accepted_keys() {
    // The canonical key set parse_proposal() accepts, kept in sync with the
    // parser above. task.grants is absent on purpose: the parser rejects it
    // (W17, I2 — trusted grants are attached runtime-side, never proposed).
    ProposalKeys k;
    k.top_level = {"task", "nodes", "revision", "resume_task_id"};
    k.task = {"id", "workspace", "requested_outcome", "source_revision", "constraints",
              "acceptance_criteria", "inputs", "budget"};
    k.node = {"id", "depends_on", "tool", "arguments", "inputs", "acceptance_checks", "budget",
              "verification", "replaces"};
    return k;
}

Acceptance accept_graph(const ExecutionGraph& g, const tools::ToolRegistry& registry,
                        std::uint64_t now_ns,
                        const std::vector<std::uint64_t>* prior_grant_usage,
                        const std::set<std::string>& pre_committed) {
    Acceptance acc;
    std::vector<Violation>& V = acc.violations;
    auto bad = [&](const std::string& node, const std::string& code, const std::string& msg) {
        V.push_back(Violation{node, code, msg});
    };

    // ---- task level ----
    if (g.task.id.empty())
        bad("", "task_id_missing", "task.id is empty");
    else if (g.task.id.size() > kMaxIdLen)
        bad("", "task_id_oversize", "task.id exceeds " + std::to_string(kMaxIdLen) + " bytes");
    if (g.revision.size() > kMaxRevisionLen)
        bad("", "revision_oversize", "revision exceeds " + std::to_string(kMaxRevisionLen) + " bytes");
    if (g.task.acceptance_criteria.empty())
        bad("", "no_acceptance_criteria", "a task must declare at least one acceptance criterion");
    if (g.task.constraints.size() > kMaxStringsPerList)
        bad("", "too_many_constraints", "constraints exceed " + std::to_string(kMaxStringsPerList));
    for (const auto& s : g.task.acceptance_criteria)
        if (s.size() > kMaxTextLen)
            bad("", "acceptance_criterion_oversize",
                "criterion exceeds " + std::to_string(kMaxTextLen) + " bytes");
    // W17 Phase 2 — task criteria are machine-checkable and shell-free. A
    // criterion outside the grammar (free prose, a build/test/runtime command,
    // invariant:command_succeeds:) is a validation error, so "no arbitrary
    // shell as a task verifier" is structural, not a promise. A result:
    // criterion must also reference a node that exists in this graph.
    for (const auto& s : g.task.acceptance_criteria) {
        TaskCriterion c;
        if (!parse_task_criterion(s, c)) {
            bad("", "criterion_not_in_grammar",
                "acceptance criterion is outside the shell-free grammar: '" + s + "'");
            continue;
        }
        if (c.kind == TaskCriterion::Kind::NodeResult) {
            bool known = false;
            for (const auto& n : g.nodes)
                if (n.id == c.node_id) {
                    known = true;
                    break;
                }
            if (!known)
                bad("", "criterion_unknown_node",
                    "acceptance criterion references unknown node: '" + c.node_id + "'");
        }
    }
    for (const auto& s : g.task.constraints)
        if (s.size() > kMaxTextLen)
            bad("", "constraint_oversize", "constraint exceeds " + std::to_string(kMaxTextLen) + " bytes");
    for (const auto& s : g.task.inputs)
        if (s.size() > kMaxIdLen)
            bad("", "task_input_oversize", "input exceeds " + std::to_string(kMaxIdLen) + " bytes");
    if (g.task.grants.size() > kMaxGrants)
        bad("", "too_many_grants", "grants exceed " + std::to_string(kMaxGrants));
    for (const auto& gr : g.task.grants) {
        if (gr.capability.empty() || gr.capability.size() > kMaxTextLen)
            bad("", "grant_capability_bad", "grant capability is empty or oversized");
        if (gr.resource_scope.empty())
            bad("", "grant_scope_missing",
                "grant has no resource_scope; use explicit '*' for unrestricted scope");
        else if (gr.resource_scope.size() > kMaxTextLen)
            bad("", "grant_scope_oversize",
                "grant resource_scope exceeds " + std::to_string(kMaxTextLen) + " bytes");
        if (gr.issuer.size() > kMaxIdLen)
            bad("", "grant_issuer_oversize",
                "grant issuer exceeds " + std::to_string(kMaxIdLen) + " bytes");
        // W12: every grant must come from a trusted authority (operator,
        // local_policy, parent_task). Empty or self-asserted issuers are
        // rejected before any operation can be accepted.
        if (gr.issuer.empty())
            bad("", "grant_issuer_missing",
                "grant has no issuer; an unissued grant is not trusted");
        else if (!is_trusted_issuer(gr.issuer))
            bad("", "grant_issuer_untrusted",
                "grant issuer '" + gr.issuer + "' is not a trusted policy authority");
    }
    if (g.task.budget.wall_ms > kMaxWallMs)
        bad("", "task_budget_exceeds_global",
            "wall_ms exceeds the global maximum " + std::to_string(kMaxWallMs));
    if (g.task.budget.max_output_bytes > kMaxOutputBytes)
        bad("", "task_budget_exceeds_global", "max_output_bytes exceeds the global maximum");
    if (g.task.budget.max_parallel > kMaxParallel)
        bad("", "task_budget_exceeds_global", "max_parallel exceeds the global maximum");
    if (g.task.budget.max_retries > kMaxRetries)
        bad("", "task_budget_exceeds_global", "max_retries exceeds the global maximum");

    // ---- node count and ids ----
    if (g.nodes.empty()) bad("", "no_nodes", "a graph must have at least one node");
    if (g.nodes.size() > kMaxNodes)
        bad("", "too_many_nodes", "nodes exceed " + std::to_string(kMaxNodes));
    std::map<std::string, std::size_t> index;
    for (std::size_t i = 0; i < g.nodes.size(); ++i) {
        const auto& n = g.nodes[i];
        if (n.id.empty())
            bad(n.id, "node_id_missing", "node id is empty");
        else if (n.id.size() > kMaxIdLen)
            bad(n.id, "node_id_oversize",
                "node id exceeds " + std::to_string(kMaxIdLen) + " bytes");
        else if (index.count(n.id))
            bad(n.id, "duplicate_node_id", "node id '" + n.id + "' is used twice");
        else
            index[n.id] = i;
    }

    // ---- edges ----
    std::size_t edges = 0;
    for (const auto& n : g.nodes) {
        for (const auto& d : n.depends_on) {
            ++edges;
            if (d.size() > kMaxIdLen)
                bad(n.id, "dependency_oversize",
                    "dependency exceeds " + std::to_string(kMaxIdLen) + " bytes");
            else if (d == n.id)
                bad(n.id, "self_edge", "node depends on itself");
            else if (!index.count(d))
                bad(n.id, "unknown_dependency", "dependency '" + d + "' names no node");
        }
    }
    if (edges > kMaxEdges)
        bad("", "too_many_edges", "edges exceed " + std::to_string(kMaxEdges));

    // ---- cycles and depth ----
    // Only meaningful when every dependency resolves; the graph is already
    // rejected if one does not.
    std::vector<std::vector<std::size_t>> adj(g.nodes.size());
    bool edges_ok = true;
    for (std::size_t i = 0; i < g.nodes.size(); ++i) {
        for (const auto& d : g.nodes[i].depends_on) {
            auto it = index.find(d);
            if (it == index.end() || d == g.nodes[i].id) {
                edges_ok = false;
                continue;
            }
            adj[i].push_back(it->second);
        }
    }
    if (edges_ok && g.nodes.size() <= kMaxNodes) {
        std::vector<int> color(g.nodes.size(), 0);
        std::size_t cycle_node = 0;
        bool found = false;
        for (std::size_t i = 0; i < g.nodes.size() && !found; ++i)
            if (color[i] == 0) found = find_cycle(adj, i, color, cycle_node);
        if (found) {
            bad(g.nodes[cycle_node].id, "cycle", "dependency graph contains a cycle");
        } else {
            std::vector<int> memo(g.nodes.size(), -1);
            std::size_t deepest = 0;
            for (std::size_t i = 0; i < g.nodes.size(); ++i)
                deepest = std::max(deepest, chain_depth(adj, i, memo));
            if (deepest > kMaxDepth)
                bad("", "graph_too_deep",
                    "dependency depth " + std::to_string(deepest) + " exceeds " +
                        std::to_string(kMaxDepth));
        }
    }

    // ---- per-node resolution ----
    std::set<std::string> has_dependents;
    for (const auto& n : g.nodes)
        for (const auto& d : n.depends_on) has_dependents.insert(d);

    std::vector<ResolvedNode> resolved(g.nodes.size());
    std::vector<std::uint64_t> sim_grant_usage(g.task.grants.size(), 0);
    if (prior_grant_usage && prior_grant_usage->size() == g.task.grants.size()) {
        sim_grant_usage = *prior_grant_usage;
    }
    for (std::size_t i = 0; i < g.nodes.size(); ++i) {
        const NodeSpec& n = g.nodes[i];
        resolved[i].node_id = n.id;

        // inputs: task inputs or producing node ids
        for (const auto& in : n.operation.inputs) {
            if (in.size() > kMaxIdLen) {
                bad(n.id, "input_oversize",
                    "input exceeds " + std::to_string(kMaxIdLen) + " bytes");
                continue;
            }
            const bool is_node = index.count(in) != 0;
            const bool is_task_input =
                std::find(g.task.inputs.begin(), g.task.inputs.end(), in) != g.task.inputs.end();
            if (!is_node && !is_task_input)
                bad(n.id, "unknown_input", "input '" + in + "' names no task input and no node");
        }

        // budget within the task's
        if (n.budget.wall_ms > g.task.budget.wall_ms)
            bad(n.id, "budget_exceeds_task", "wall_ms exceeds the task budget");
        if (n.budget.max_output_bytes > g.task.budget.max_output_bytes)
            bad(n.id, "budget_exceeds_task", "max_output_bytes exceeds the task budget");
        if (n.budget.max_parallel > g.task.budget.max_parallel)
            bad(n.id, "budget_exceeds_task", "max_parallel exceeds the task budget");
        if (n.budget.max_retries > g.task.budget.max_retries)
            bad(n.id, "budget_exceeds_task", "max_retries exceeds the task budget");

        // acceptance checks
        if (n.acceptance_checks.size() > kMaxChecksPerNode)
            bad(n.id, "too_many_acceptance_checks",
                "acceptance checks exceed " + std::to_string(kMaxChecksPerNode));
        for (const auto& c : n.acceptance_checks) {
            if (c.size() > kMaxTextLen)
                bad(n.id, "acceptance_check_oversize",
                    "acceptance check exceeds " + std::to_string(kMaxTextLen) + " bytes");
            if (g.model_proposal && c != "result:ok") {
                TaskCriterion check;
                if (!parse_task_criterion(c, check) || check.kind != TaskCriterion::Kind::Invariant)
                    bad(n.id, "node_check_not_in_grammar",
                        "proposal node checks must use result:ok or a shell-free file invariant");
            }
        }
        if (n.verification && !has_dependents.count(n.id)) {
            const std::string criterion = "result:" + n.id + ":ok";
            if (std::find(g.task.acceptance_criteria.begin(), g.task.acceptance_criteria.end(),
                          criterion) == g.task.acceptance_criteria.end() &&
                std::find(g.task.acceptance_criteria.begin(), g.task.acceptance_criteria.end(),
                          "task:all_committed") == g.task.acceptance_criteria.end())
                bad(n.id, "unused_verification", "verification node must feed a task criterion");
        }
        if (pre_committed.count(n.id)) continue;

        // tool resolution
        if (n.operation.tool.empty()) {
            bad(n.id, "tool_missing", "node names no tool");
        } else if (n.operation.tool.size() > kMaxIdLen) {
            bad(n.id, "tool_oversize",
                "tool name exceeds " + std::to_string(kMaxIdLen) + " bytes");
        } else {
            const core::Json* schema = registry.get_schema(n.operation.tool);
            if (!schema) {
                bad(n.id, "unknown_tool", "tool '" + n.operation.tool + "' is not registered");
            } else {
                const tools::ToolContract c = registry.contract_of(n.operation.tool);
                resolved[i].contract = c;
                if (!c.supervised_ok())
                    bad(n.id, "unclassified_contract",
                        "tool '" + n.operation.tool +
                            "' has no effect/retry/parallel contract; a graph is supervised "
                            "execution and fails closed");
                const std::string dumped = core::json_dump(n.operation.arguments);
                if (dumped.size() > kMaxArgBytes)
                    bad(n.id, "args_oversize",
                        "arguments exceed " + std::to_string(kMaxArgBytes) + " bytes");
                if (const core::Json* params = tools::schema_parameters(*schema)) {
                    for (const auto& e : tools::validate_arguments(*params, n.operation.arguments))
                        bad(n.id, "bad_arguments", e.at + ": " + e.message);
                }
                resolved[i].scope = tools::resolve_scope(
                    c, n.operation.tool, registry.get_toolset_for_tool(n.operation.tool),
                    n.operation.arguments);
                resolved[i].required_capabilities = required_capabilities_for(c.effect);
                for (const auto& cap : resolved[i].required_capabilities) {
                    bool any_authorized = false;
                    std::size_t chosen = static_cast<std::size_t>(-1);
                    for (std::size_t gi = 0; gi < g.task.grants.size(); ++gi) {
                        const auto& gr = g.task.grants[gi];
                        // W12: coverage is trusted issuer + capability + strict
                        // resource scope + expiry + cumulative grant budget.
                        if (!grant_authorizes(gr, cap, resolved[i].scope, now_ns,
                                              g.task.workspace))
                            continue;
                        any_authorized = true;
                        if (gr.budget > 0 && sim_grant_usage[gi] >= gr.budget) continue;
                        chosen = gi;
                        break;
                    }
                    if (chosen != static_cast<std::size_t>(-1)) {
                        if (g.task.grants[chosen].budget > 0) ++sim_grant_usage[chosen];
                    } else if (any_authorized) {
                        bad(n.id, "grant_budget_exceeded",
                            "effect requires capability '" + cap +
                                "' and all matching task grants have exhausted their budget");
                    } else {
                        bad(n.id, "missing_capability",
                            "effect requires capability '" + cap +
                                "' and no trusted task grant authorizes it (issuer, capability, "
                                "scope and expiry)");
                    }
                }
            }
        }

        // terminal nodes must carry acceptance conditions
        if (!has_dependents.count(n.id) && n.acceptance_checks.empty())
            bad(n.id, "no_acceptance_check",
                "a terminal node must declare at least one acceptance check");
    }

    // ---- parallel scope conflicts ----
    // Two nodes not ordered by a dependency may still run beside each other.
    // If either mutates and their resolved scopes conflict, the graph is
    // rejected: the author must order them with depends_on (masterplan §6.2).
    if (edges_ok && g.nodes.size() <= kMaxNodes) {
        for (std::size_t i = 0; i < g.nodes.size(); ++i) {
            for (std::size_t j = i + 1; j < g.nodes.size(); ++j) {
                if (pre_committed.count(g.nodes[i].id) || pre_committed.count(g.nodes[j].id) ||
                    reaches(adj, i, j) || reaches(adj, j, i)) continue;
                const ResolvedNode& a = resolved[i];
                const ResolvedNode& b = resolved[j];
                if (!a.contract.mutates() && !b.contract.mutates()) continue;
                if (tools::scopes_conflict(a.scope, b.scope))
                    bad(g.nodes[i].id, "scope_conflict",
                        "nodes '" + g.nodes[i].id + "' and '" + g.nodes[j].id +
                            "' touch conflicting resources and are not ordered by a dependency");
            }
        }
    }

    if (!V.empty()) return acc;
    acc.ok = true;
    ValidatedGraph vg;
    vg.graph = g;
    vg.digest = graph_digest(g);
    vg.nodes = std::move(resolved);
    acc.graph = std::move(vg);
    return acc;
}

}  // namespace execution
}  // namespace dd
