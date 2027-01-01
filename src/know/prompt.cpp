// src/know/prompt.cpp — impl of dd/know/prompt.hpp.
#include "dd/know/prompt.hpp"

#include <algorithm>
#include <cctype>

namespace dd {
namespace know {

PromptComposer& PromptComposer::section(const std::string& text) {
    const size_t b = text.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return *this;
    sections_.push_back(text.substr(b, text.find_last_not_of(" \t\r\n") - b + 1));
    return *this;
}

std::string PromptComposer::str() const {
    std::string out;
    for (const auto& s : sections_) out += (out.empty() ? "" : "\n\n") + s;
    return out;
}

std::string PromptComposer::retrieval_contract(const Contract& c) {
    std::string s =
        "## Retrieval\n"
        "The harness looks things up for you and attaches <retrieval> notes: pointers" +
        std::string(c.skills && c.memory ? " to skills and memories" : c.skills ? " to skills" : c.memory ? " to memories" : "") +
        ", and the text of the one it is sure of, opened for you (<skill>, <memory>). "
        "Follow matching standing_memory instructions attached from the operator's pinned cards. A note after a tool result means the task shifted, a call failed, or the memory answered late.\n";
    if (c.memory)
        s += "- <memory-context> is the automatic Mazemaker recall. For history, use a matching hit and cite its ID and similarity. "
             "Open cut rows with read_file(\"mem://id\"). Call mazemaker_recall only if no lookup ran. A pending lookup is already running.\n";
    if (c.skills || c.memory) {
        s += "- A pointer that fits the task MUST be opened before you act on it:";
        if (c.skills) s += " read_file(\"skill://name\")";
        if (c.skills && c.memory) s += ",";
        if (c.memory) s += " read_file(\"mem://id\")";
        s += ". A long skill continues with #2, #3.\n";
    }
    s += "- NEVER guess a path, a command or a name. Not sure where something is:";
    s += c.find ? " find(\"what you are looking for\") first, then read what it returns.\n" : " look with list_dir or a search command first, then read.\n";
    s += "- Live state (GPU, RAM, files, ports, the running model): run the command. Memory is history and may be out of date.\n";
    s += std::string("- The same call twice with the same result means stop") + (c.find ? ": find(), then change the approach.\n" : ": change the approach.\n");
    if (c.memory)
        s += "- The harness already writes every finished turn to the maze. Save only distilled facts with mazemaker_remember "
             "(labels decision:, bug:, fact:, invariant:, ops:, status:).\n";
    if (c.memory && c.plan)
        s += "- When your plan reaches all-done the harness writes the closed ledger as status:plan:<session>:<rev>. "
             "Record durable findings before the turn ends, one mazemaker_remember per fact, with the path, number or command that proves it.\n";
    return s;
}

std::string PromptComposer::workflow_contract(const Contract& c) {
    std::string s =
        "## Workflow\n"
        "- A task with more than one step gets a plan first: write it with `todo`, a few items saying what will change, then work it in order.\n"
        "- The ledger rides the tape as numbered revisions: the first of an epoch carries the whole list, later ones only what moved, and a higher revision number wins. After a rebase the list comes back as the anchor of the new epoch.\n"
        "- Facts come from running, not guessing. Read the file, run the command, look at what it actually returned.\n"
        "- A change is not done when it compiles; it is done when the thing that changed was run and its result was looked at.\n"
        "- Fix the cause. Suppressing an error or special-casing an input to make a symptom disappear is not a fix.\n"
        "- Plan the next three steps, including how to verify the result. Continue through verification while the work is authorized. Independent steps run together; steps that depend on an earlier result run in order.\n"
        "- Skills are guidelines you read and adapt, not a ritual to follow exactly.\n"
        "- Reasoning discipline: optimize for verified completion, not reasoning length. Establish facts once and preserve them — never re-derive established facts without contradictory evidence. Repetition is not verification. When enough evidence supports an action, stop deliberating and act immediately.\n";
    if (c.learn) s += "- Close a turn by recording what is true now: the decision, the path, the number — not a retelling of the work.\n";
    return s;
}

std::string PromptComposer::engineering_preflight_contract(const Contract& c) {
    std::string s = "## Engineering preflight\n";
    if (c.memory || c.find || c.skills) {
        s += "On a repository, compiler, binary-format, protocol or runtime task, before the first mutation"
             " and before reconstructing a technical contract from memory, open what the retrieval section"
             " above offers for it";
        if (c.memory) s += " — <memory-context> and mem:// rows";
        if (c.find) s += ", find() with the exact symbol, error or path";
        if (c.skills) s += ", the skill catalogue";
        s += "; then inspect the current source of truth — implementation, declaration, tests, fixtures —"
             " before acting on a remembered contract. A memory is a revisioned lead: it agrees with the"
             " current source, or it is history.\n";
    } else {
        s += "On a repository, compiler, binary-format, protocol or runtime task, before the first mutation"
             " inspect the current source of truth — implementation, declaration, tests, fixtures — before"
             " acting on a remembered contract.\n";
    }
    s += "A first unfamiliar compiler, parser or protocol failure is a reason to retrieve now, not after"
         " repeating the failure.";
    return s;
}

std::string PromptComposer::catalogue_map(const std::vector<std::string>& lines) {
    std::string body;
    for (const auto& l : lines)
        if (!l.empty()) body += "- " + l + "\n";
    if (body.empty()) return "";
    return "Catalogues you can search:\n" + body;
}

std::string PromptComposer::harness_contract(const Harness& h) {
    // The one section that says what the model is inside. It exists because a model that is told
    // only "here are tools" reads Ariadne as an anonymous chat box: it guesses paths, re-asks what
    // memory already holds, and never reaches for a child. Every sentence names a capability this
    // turn actually has — a child, which cannot delegate, does not get the delegation line.
    std::string s = "## The harness\n";
    s += "You are the model inside Ariadne " + (h.version.empty() ? std::string("(the C++ agent harness)") : h.version) +
         ", a C++ agent harness: this prompt, the tape that carries the conversation, and " +
         (h.tools ? std::to_string(h.tools) + " tools" : std::string("the tools")) + ".\n";
    s += "- Tools: read_file / write_file / edit_file / list_dir on paths, run_terminal for a shell, "
         "job to start and watch a long command";
    if (h.background) s += " (its status/wait/kill live under job)";
    s += ", todo for the plan.\n";
    if (h.memory)
        s += "- Memory: mazemaker is the harness's past. Every finished turn is written to it, recall for a "
             "turn is attached to you automatically, and mazemaker_recall / mazemaker_get / mazemaker_think "
             "ask it directly. When the work ends with a fact worth keeping (a decision, a path, a number), "
             "save it with mazemaker_remember.\n";
    else
        s += "- Memory: no mazemaker server is configured for this home, so nothing is recalled for you and no\n"
             "  turn is written back. Say so rather than guessing at history.\n";
    if (h.skills)
        s += "- Skills: the catalogue map below names what exists; find(\"what you are doing\") ranks skills, "
             "memories and deferred tools, skills_list(\"<group>\") names them, read_file(\"skill://<name>\") opens one.\n";
    if (h.delegate) {
        const std::string fan = h.fan > 0 ? "up to " + std::to_string(h.fan) : std::string("several");
        if (h.slots >= 2)
            s += "- Parallel decoding: this engine decodes " + std::to_string(h.slots) + " conversations at once, one slot each, so "
                 "independent work belongs in a batch. delegate_task with tasks:[{goal,context},…] (" + fan + ") runs the "
                 "children side by side, " + std::to_string(h.slots) + " decoding at the same moment and any beyond that waiting "
                 "for a free slot. Split anything with independent parts — modules to audit, files to read, questions to "
                 "research, checks to run — into ONE batch instead of walking through them one after another; steps that "
                 "depend on an earlier result, and a task you could finish in one call, stay with you.\n";
        else if (h.slots == 1)
            s += "- Delegation and the engine: this engine decodes one conversation at a time, so children take turns on "
                 "it. Delegate to keep a long read out of your own context, not to go faster.\n";
        s += "- Delegation: delegate_task with tasks:[{goal,context},…] (" + fan + ") runs children in "
             "PARALLEL, each with its own transcript, the same working directory and the same tools; read "
             "the same files twice rather than delegating a task you could finish in one call. Results "
             "come back in task order; a child cannot delegate further. A batch holds the turn until it "
             "finishes unless you say action:\"start\": that returns a job_id at once, and the children run "
             "on while you do other work — action:\"status\" polls, \"wait\" blocks, \"collect\" takes the "
             "results, \"kill\" stops them. Collect before the turn ends; the results are all that survives it.\n";
    }
    if (h.depth == 0)
        s += "- You are the top-level turn: the operator reads your answer, so make it the finding, not a "
             "log of the steps.\n";
    else
        s += "- You are a delegate child (depth " + std::to_string(h.depth) +
             "): your summary is the only thing the parent sees. Report what you did, what you found, the "
             "files you touched and what failed.\n";
    if (h.desktop)
        s += "- Isolated desktop: desktop_* tools drive Ariadne's containerized X11 display (see Desktop discipline below).\n";
    if (h.autonomous_loop)
        s += "- Autonomous loop: you can participate in a closed plan→execute→verify→learn→laboratory loop through the execution fabric. "
             "Propose graphs with ariadne_submit_execution_graph; the fabric checks per-node capabilities and budgets, executes, "
             "verifies task-level acceptance criteria and journals evidence. After a partial verdict, use the returned task ID "
             "as resume_task_id and preserve committed nodes and the original acceptance criteria. "
             "With learning enabled, verified outcomes can create probation skills and journaled lab hypotheses. "
             "Lab promotion requires an operator decision.\n";
    s += "- The tape compresses the middle of a long conversation and keeps the plan when it rebases: a "
         "fact that must survive belongs in the plan (todo) or in memory, not in a sentence you hope is "
         "still there.\n";
    return s;
}

std::string PromptComposer::desktop_contract() {
    return
        "## Isolated desktop (live visual stream — plan ahead, execute in batches)\n"
        "You have continuous live awareness of Ariadne's isolated X11 desktop:\n"
        "- Turn-start state + live frame are ALREADY delivered in <desktop-live>. NEVER call desktop_status or desktop_snapshot before acting — act immediately.\n"
        "- Execute multi-step actions in ONE `desktop_act(steps=[...])` call (e.g. click-from + click-to for a board move, click + type + Return, drag + confirm). `capture_id` and `revision` are managed automatically by the harness — never waste a turn taking a screenshot just to refresh `capture_id`.\n"
        "- Every `desktop_act` / `desktop_click` / `desktop_drag` automatically waits for the UI/opponent response, settles, and returns `changed`, `bbox`, and the new live PNG frame (with an automatic yellow coordinate grid if `changed=false`).\n"
        "- Calibrate geometry ONCE from a gridded frame or visible sidebar/move list, then keep a compact stateful ledger (orientation, active side, last confirmed move/delta, target). NEVER rediscover orientation or re-scan unchanged squares/elements from pixels on later turns.\n"
        "- Think fast, look 2–3 moves ahead, act immediately (OBSERVE -> INTERPRET -> DECIDE -> ACT -> VERIFY): once an action is supported, stop deliberating and call the tool right away. Keep output to 2–5 terse lines.";
}

PromptComposer::Instructions PromptComposer::instructions_mode(const std::string& configured, bool /*is_maze*/) {
    std::string c;
    for (char ch : configured) c.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    if (c == "harness") return Instructions::Harness;
    if (c == "verbatim") return Instructions::Verbatim;
    if (c == "off" || c == "false" || c == "none") return Instructions::Off;
    return Instructions::Verbatim;
}

std::string PromptComposer::server_instructions(Instructions mode, const std::string& text) {
    return mode == Instructions::Verbatim ? text : std::string();
}

}  // namespace know
}  // namespace dd
