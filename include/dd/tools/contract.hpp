#pragma once
// W3 — tool contract metadata. A tool declares what it does to the world, how
// a failed call may be retried, and whether it may run beside other calls.
// The registry refuses malformed arguments at the dispatch boundary, and the
// agent's parallel decision reads these classes instead of name lists.
#include "dd/core/json.hpp"

#include <string>
#include <vector>

namespace dd {
namespace tools {

// What a call changes outside this process. Unknown is the legacy class: a
// tool nobody has classified (every MCP tool, every harness bridge) lands
// here and may not enter supervised execution.
enum class Effect {
    Unknown,        // not classified
    Read,           // observes; nothing outside the process changes
    WriteFs,        // mutates the filesystem
    Process,        // spawns, signals or waits on processes
    Network,        // reads a remote endpoint
    ExternalWrite,  // mutates state behind an endpoint (memory, ticket, device)
};

// What a retry of a failed call costs.
enum class Retry {
    Unknown,   // not classified
    Safe,      // pure read: retry as often as the budget allows
    Idempotent,// re-running produces the same state
    Once,      // re-running duplicates a side effect (a posted message, a new job)
    Never,     // re-running is wrong (a patch whose context has moved, a kill)
};

// Whether the call may run beside others.
enum class Parallel {
    Unknown,   // not classified
    Safe,      // no shared resource
    PathScoped,// conflicts only on the paths it resolves to
    Exclusive, // nothing else may run beside it
};

struct ToolContract {
    Effect effect = Effect::Unknown;
    Retry retry = Retry::Unknown;
    Parallel parallel = Parallel::Unknown;

    bool classified() const { return effect != Effect::Unknown; }
    // Supervised execution — calls running unattended, side by side, with no
    // human between the model and the effect — needs all three declared.
    bool supervised_ok() const {
        return classified() && retry != Retry::Unknown && parallel != Parallel::Unknown;
    }
    bool mutates() const {
        return effect == Effect::WriteFs || effect == Effect::Process || effect == Effect::ExternalWrite;
    }
    static const char* effect_name(Effect);
    static const char* retry_name(Retry);
    static const char* parallel_name(Parallel);
};

// The resources a call touches, resolved from its arguments.
struct ResourceScope {
    bool resolved = false;
    std::vector<std::string> paths;  // normalised absolute; ~ expanded
    std::string program;             // process class (shell, job, child agent)
    std::string endpoint;            // MCP server name or remote host
    bool exclusive = false;          // nothing else may run beside it
    bool empty() const { return resolved && paths.empty() && program.empty() && endpoint.empty() && !exclusive; }
};

// Expand ~ and make absolute without touching the filesystem.
std::string normalise_path(const std::string& p);

// Resolve a call's resources. `toolset` is the registering toolset (the MCP
// server name); it is empty for built-ins.
ResourceScope resolve_scope(const ToolContract& c, const std::string& name,
                            const std::string& toolset, const core::Json& args);

// Two calls conflict when either is exclusive, they share a path (equal or
// ancestor), or they name the same endpoint.
bool scopes_conflict(const ResourceScope& a, const ResourceScope& b);

// ---- built-in inventory ----
// The contract of a statically registered tool. A name that is not built in
// returns a default-constructed (Unknown) contract: legacy mode.
bool is_builtin_tool(const std::string& name);
ToolContract builtin_contract(const std::string& name);

// ---- argument validation ----
struct ArgError {
    std::string at;       // JSON-pointer-ish path to the offending value
    std::string message;  // what is wrong, in words a model can act on
};

// The schema object of a stored tool schema: `{description, parameters}` or an
// inline schema, mirroring the wire repair in get_definitions. Null when the
// schema declares no parameters at all.
const core::Json* schema_parameters(const core::Json& schema);

// Validate `args` against a `parameters` schema. Enforces only what the
// schemas in this repo actually declare: required keys, declared types,
// `enum` membership, and unknown keys when `additionalProperties` is false.
// An empty result means the arguments may reach the handler.
std::vector<ArgError> validate_arguments(const core::Json& parameters, const core::Json& args);

// The validation failure as one tool-error JSON string, naming the tool.
std::string arg_error_json(const std::string& tool, const std::vector<ArgError>& errs);

}  // namespace tools
}  // namespace dd