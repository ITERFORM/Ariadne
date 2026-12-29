// W4 — proposal parsing and graph acceptance. See include/dd/execution/validate.hpp.
#include "dd/execution/validate.hpp"

#include <algorithm>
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
    if (grant.expires_at_ns != 0 && now_ns != 0 && grant.expires_at_ns < now_ns) return false;
    if (grant.capability == capability) return true;
    // A profiled grant covers the bare capability: "process.spawn:sandboxed"
    // covers "process.spawn".
    const std::string prefix = capability + ":";
    return grant.capability.size() > prefix.size() &&
           grant.capability.compare(0, prefix.size(), prefix) == 0;
}

}  // anon

ExecutionGraph parse_proposal(const core::Json& proposal, std::vector<std::string>& errors) {
    ExecutionGraph g;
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
    if (!as_str_field(obj_get(*task_v, "id"), s, "task.id", errors)) return g;
    g.task.id = s;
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

    if (const core::Json* gv = obj_get(*task_v, "grants")) {
        if (gv->type != core::Json::Arr) {
            errors.push_back("task.grants: not an array");
            return g;
        }
        if (gv->arr.size() > kParseMaxArray) {
            errors.push_back("task.grants: too many elements");
            return g;
        }
        for (const auto& e : gv->arr) {
            if (!e || e->type != core::Json::Obj) {
                errors.push_back("task.grants[]: not an object");
                return g;
            }
            CapabilityGrant gr;
            if (!as_str_field(obj_get(*e, "capability"), gr.capability, "task.grants[].capability",
                              errors))
                return g;
            if (const core::Json* v = obj_get(*e, "resource_scope")) {
                if (!as_str_field(v, gr.resource_scope, "task.grants[].resource_scope", errors))
                    return g;
            }
            if (const core::Json* v = obj_get(*e, "issuer")) {
                if (!as_str_field(v, gr.issuer, "task.grants[].issuer", errors)) return g;
            }
            if (const core::Json* v = obj_get(*e, "expires_at_ns")) {
                if (!as_u64_field(v, gr.expires_at_ns, "task.grants[].expires_at_ns", errors))
                    return g;
            }
            if (const core::Json* v = obj_get(*e, "budget")) {
                if (!as_u64_field(v, gr.budget, "task.grants[].budget", errors)) return g;
            }
            g.task.grants.push_back(gr);
        }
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
        g.nodes.push_back(node);
    }

    if (const core::Json* v = obj_get(proposal, "revision")) {
        if (!as_str_field(v, s, "revision", errors)) return g;
        g.revision = s;
    }
    return g;
}

Acceptance accept_graph(const ExecutionGraph& g, const tools::ToolRegistry& registry,
                        std::uint64_t now_ns) {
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
        if (gr.resource_scope.size() > kMaxTextLen)
            bad("", "grant_scope_oversize",
                "grant resource_scope exceeds " + std::to_string(kMaxTextLen) + " bytes");
        if (gr.issuer.size() > kMaxIdLen)
            bad("", "grant_issuer_oversize",
                "grant issuer exceeds " + std::to_string(kMaxIdLen) + " bytes");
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
        for (const auto& c : n.acceptance_checks)
            if (c.size() > kMaxTextLen)
                bad(n.id, "acceptance_check_oversize",
                    "acceptance check exceeds " + std::to_string(kMaxTextLen) + " bytes");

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
                    bool covered = false;
                    for (const auto& gr : g.task.grants)
                        if (grant_covers(gr, cap, now_ns)) {
                            covered = true;
                            break;
                        }
                    if (!covered)
                        bad(n.id, "missing_capability",
                            "effect requires capability '" + cap +
                                "' and no task grant covers it");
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
                if (reaches(adj, i, j) || reaches(adj, j, i)) continue;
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
