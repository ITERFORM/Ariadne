#pragma once
// dd/tools/delegate_tool.hpp — sub-agents: the parent side of delegate_task.
// Port of tools/delegate_tool.py (the spawn/run/report half; the child is the
// dd::agent::Agent loop itself, not a port of it).
//
// Shape, faithful to the Python tool:
//   delegate_task(goal, context?, toolsets?, max_iterations?)   one child
//   delegate_task(tasks=[{goal, context?, toolsets?}, ...], ...) up to
//                kDelegateMaxChildren children, run concurrently
//   -> {"results":[{task_index,status,summary,api_calls,duration_seconds,
//                   exit_reason,tokens,...}, ...],"total_duration_seconds":N}
//
// Background (added 2026-11-09): a batch need not hold the turn hostage. With
// `action:"start"` (or `background:true`) the call returns at once with a job_id while the
// children run, and `action:"status"|"wait"|"collect"|"kill"` + `job_id` looks at them;
// `action:"list"` names the live jobs. Jobs live in a fixed pool of kDelegateMaxJobs, one
// slot per job, no mutex: a slot moves Free -> Starting -> Running -> Finished -> Free, and
// only the last child to finish publishes Finished, so a collector that sees it (acquire)
// can read every result cell. A job outlives the turn that started it and never dereferences
// the parent Agent: model, gate and depth are copied at start, and the wire is copied by
// value. `kill` sets the job's own stop flag, which the child's wire call, its shell call and
// its loop all watch — the turn that started the job is not affected.
// A child is a fresh Agent with its own transcript, its own HttpLLM (the wire
// config copied from the parent's transport) and its own tool registry (the
// file and terminal tools; the todo ledger is the child's own). Depth is
// bounded: a child one hop deeper than its parent, delegation ends at
// kDelegateMaxDepth. The parent's ToolGate stays in charge: a child's calls
// are vetoed by the same gate, so a device paired without local tools cannot
// reach them through a child.

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "dd/core/json.hpp"
#include "dd/tools/mcp.hpp"
#include "dd/tools/shell.hpp"

namespace dd {
namespace agent {
class Agent;
class HttpLLM;
struct LLMClient;
}  // namespace agent
namespace know {
class Resolver;
}  // namespace know

namespace tools {

constexpr int kDelegateMaxChildren = 32;   // children per call (the Python tool stops at 3); the engine's slots decide how many decode at once
constexpr int kDelegateMaxDepth = 2;       // delegate_tool.py MAX_DEPTH
constexpr int kDelegateMaxIterations = 50; // delegate_tool.py DEFAULT_MAX_ITERATIONS
constexpr int kDelegateMaxJobs = 8;        // background jobs alive at once; a slot is reused when collected

// The children alive or lately ended, as the screen shows them. A fixed table the child threads
// write and the render thread reads: no lock, no allocation on a child's side.
constexpr int kDelegateLanes = 128;
struct ChildView {
    long serial = 0;       // claim order across the whole run
    int batch = 0;         // the delegate_task call that started it
    int task = 0, depth = 0;
    char state = 'r';      // r running, d completed, f failed, k killed or interrupted
    int calls = 0;
    long in_tokens = 0, out_tokens = 0;
    double ms = 0;         // running: so far; ended: the child's wall
    std::string goal, now; // what it was told; what it is doing
};
// The newest wave: every child still running, and the finished siblings of the oldest running batch
// (or of the last batch when none runs), in batch and task order. Returns how many are running.
int delegate_children(std::vector<ChildView>& out);

// The focused prompt a child runs on (delegate_tool.py::_build_child_system_prompt).
// `workspace_path` empty means the paragraph is left out. `catalogue` is the census map the
// parent's router prints (one line per catalogue); non-empty, the prompt carries it with the
// mandatory-skill paragraph — skills are organs of every instance, not privileges of the top.
std::string delegate_child_prompt(const std::string& goal, const std::string& context,
                                  const std::string& workspace_path,
                                  const std::vector<std::string>& catalogue = {});

// The delegate_task tool schema, for register_tool at the call site. `slots` is what the engine decodes at
// once: 0 unknown (a remote endpoint), 1 one conversation at a time, N that many side by side.
core::Json delegate_tool_schema(int slots = 0);

struct DelegateToolDeps {
    agent::Agent* parent = nullptr;             // depth source; must outlive the handler
    const agent::HttpLLM* transport = nullptr;  // wire config the children copy
    // In-process override (tests, and a harness that owns its own client): a
    // child's transport comes from here, one fresh client per child, instead
    // of a copy of `transport`. Set: `transport` may be null. Called once per
    // task on the handler's own thread, before any child thread starts.
    std::function<std::shared_ptr<agent::LLMClient>()> llm_factory;
    std::string workspace_hint;                 // absolute dir named in the child prompt; "" = none
    std::string skills_root;                    // edit_file's learned-skill annotation root; "" = none
    ShellPolicy shell_policy;                   // the same denylist the parent's terminal runs under
    // ---- the organs the parent has, the children get too (all optional; null/empty = off) ----
    // The parent's know resolver: children register find/skill_load/skills_list with the same
    // schemas, and their read_file resolves skill:// and mem:// through it. Without it a child
    // is amnesiac about the catalogues and cannot open a skill at all.
    know::Resolver* resolver = nullptr;
    // The census map (Router::map(), one line per catalogue), snapshotted at registration: the
    // child prompt names it so "globally available" is true of the child's window too.
    std::vector<std::string> catalogue;
    // The maze server's tools, proxied: each child registers them under the same names and
    // schemas the parent's model sees, forwarding to the same MCPClient. This is what makes
    // mazemaker recall/get an organ of the sub-agent, not a privilege of the top level.
    struct MazeTool {
        std::string name;
        core::Json schema;          // as the parent registered it: description + parameters
        MCPClient* client = nullptr;
        bool write_blocked = false; // this run writes nothing to the maze (DD_NO_SOAK)
    };
    std::vector<MazeTool> maze_tools;
    // Live slot probe: how many decode slots are free now, -1 when unknown (a remote endpoint,
    // or an engine with a single slot where children merely serialize). Set, the handler starts
    // no child while none is free — a batch that would only park behind this conversation is
    // refused with a message the model can act on.
    std::function<int()> free_slots;
};

// The delegate_task handler. Never throws: every failure is a result entry or
// a {"error":...} tool result, exactly as the Python tool answers.
std::function<std::string(const core::Json&)> make_delegate_tool(const DelegateToolDeps& deps);

}  // namespace tools
}  // namespace dd
