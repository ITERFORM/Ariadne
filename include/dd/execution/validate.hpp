#pragma once
// W4 — proposal parsing and graph acceptance. A model proposes a graph; the
// system resolves every operation against the tool registry, checks the
// proposal's budgets and grants against the task, and only then does the
// graph exist in an executable form. The executor never receives a graph
// that has not been through accept_graph().
#include "dd/execution/graph.hpp"
#include "dd/tools/contract.hpp"
#include "dd/tools/registry.hpp"

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace dd {
namespace execution {

struct Violation {
    std::string node_id;  // empty: a task-level violation
    std::string code;     // stable machine-readable identifier
    std::string message;
};

// What the graph resolved to, per node. This — not the proposal — is what the
// executor runs: the contract came from the registry, the capabilities from
// the task's grants.
struct ResolvedNode {
    std::string node_id;
    tools::ToolContract contract;
    std::vector<std::string> required_capabilities;
    tools::ResourceScope scope;
};

struct ValidatedGraph {
    ExecutionGraph graph;
    std::string digest;  // graph_digest(graph)
    std::vector<ResolvedNode> nodes;  // parallel to graph.nodes
};

struct Acceptance {
    bool ok = false;
    std::vector<Violation> violations;  // empty when ok
    std::optional<ValidatedGraph> graph;
};

// Parse a model proposal into an ExecutionGraph. The parser only shapes data:
// it never consults the registry and never fills in effect, retry, parallel or
// capability fields (the model has no way to). Malformed proposals yield a
// default graph and at least one error.
ExecutionGraph parse_proposal(const core::Json& proposal, std::vector<std::string>& errors);

// W17 (Phase 1): the canonical set of proposal keys parse_proposal accepts.
// The proposal tool's schema (proposal_tool_entry) is built to match this set
// and the schema-parity test asserts the two agree, so the tool schema and the
// parser cannot drift. `task.grants` is deliberately absent: the parser
// REJECTS it (trusted grants are attached runtime-side, I2), so it is not a
// proposal field. Keep in sync with parse_proposal() in validate.cpp.
struct ProposalKeys {
    std::vector<std::string> top_level;  // keys at the proposal root
    std::vector<std::string> task;       // keys under "task"
    std::vector<std::string> node;       // keys under each "nodes[]" element
};
ProposalKeys proposal_accepted_keys();

// Accept a parsed graph. Checks, in order: task identity and acceptance
// criteria; trusted grant issuers and non-empty scopes; node count, unique
// bounded ids, dependency edges (no self-edges, no unknown dependencies, no
// cycles, bounded depth); every operation resolves to a registered tool whose
// contract is classified (an unclassified contract fails closed — a graph is
// supervised execution); arguments within bounds and schema-valid; the
// resolved effect's capabilities covered by the task's grants (issuer,
// capability, resource scope, expiry and cumulative budget); node budgets
// within the task's; every referenced input produced by a node or declared as
// a task input; terminal nodes carry acceptance conditions; and nodes that are
// not ordered by a dependency may not have conflicting resource scopes (the
// author must order them with depends_on).
//
// On any violation: ok=false, the violations list, and no graph — the
// executor cannot receive it. On success: ok, the resolved nodes, and the
// digest. When prior_grant_usage is non-null (parallel to g.task.grants),
// already-consumed counts are accounted for when checking grant budgets.
Acceptance accept_graph(const ExecutionGraph& g, const tools::ToolRegistry& registry,
                        std::uint64_t now_ns = 0,
                        const std::vector<std::uint64_t>* prior_grant_usage = nullptr,
                        const std::set<std::string>& pre_committed = {});

// The capabilities an effect requires. Read is the only effect that needs no
// grant; everything else names one. Kept here, next to the check that uses
// it, so the mapping is visible in one place.
std::vector<std::string> required_capabilities_for(tools::Effect effect);

// W12: true only for the trusted policy authorities that may mint capability
// grants ("operator", "local_policy", "parent_task"). Anything else — empty,
// "coordinator", "model", etc. — is untrusted and rejected.
bool is_trusted_issuer(const std::string& issuer);

// W12: does this grant authorize this capability over this resolved scope at
// this instant? One predicate shared by the validator (accept_graph) and the
// scheduler's pre-dispatch recheck so the two never diverge: trusted issuer,
// capability match (including profiled grants such as "process.spawn:sandboxed"
// covering "process.spawn"), strict resource-scope containment (explicit "*"
// for unrestricted; empty fails closed; symlinks resolved for path scopes),
// and expiry.
bool grant_authorizes(const CapabilityGrant& grant, const std::string& capability,
                      const tools::ResourceScope& scope, std::uint64_t now_ns,
                      const std::string& workspace = "");

}  // namespace execution
}  // namespace dd
