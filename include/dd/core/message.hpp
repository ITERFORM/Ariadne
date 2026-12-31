#pragma once
// dd/core/message.hpp — the wire message model (run_agent.py message dicts).
//
// A message is a dict in Python: {role, content, tool_calls?, tool_call_id?,
// name?, finish_reason?, reasoning?}. Roles: system|user|assistant|tool.
// An assistant message may carry tool_calls; a tool message answers one via
// tool_call_id. tool_calls entries are {id, type:"function",
// function:{name, arguments}} on the wire.

#include <string>
#include <vector>
#include <cstddef>
#include <dd/core/json.hpp>

namespace dd {
namespace core {

// One image riding a message on the wire. The payload is base64 with the
// container it came from named; the digest is the sha256 of the RAW bytes,
// so the transcript can name an image it no longer carries and a re-read of
// the same file is the same digest (the text side of the tool result keeps
// that name even when the wire pruned the payload).
struct ImageRef {
    std::string digest;  // sha256 hex of the raw bytes
    std::string mime;    // image/jpeg, image/png, image/gif, image/webp
    std::string b64;     // base64 of the raw bytes (the payload the wire ships)
};

struct ToolCall {
    std::string id;          // call id (deterministic when provider omits it)
    std::string name;        // function.name
    std::string arguments;   // function.arguments (JSON string)
};

struct Message {
    std::string role;                 // system|user|assistant|tool
    std::string content;              // may be empty
    std::vector<ToolCall> tool_calls; // assistant only
    std::vector<ImageRef> images;     // images that ride this message on the wire
    std::string tool_call_id;         // tool-result only: answers this call
    std::string name;                 // optional
    std::string finish_reason;        // assistant: "tool_calls"|"stop"|...
    std::string reasoning;            // assistant reasoning trace (optional)
    bool reasoning_cut = false;       // the context dropped it on purpose: the wire says so (reasoning_content ""), so a server
                                      // that remembers its own thinking (limbo) does not put it back
    int64_t duration_ms = 0;          // tool-result only: wall time the tool took; never on the wire

    bool has_tool_calls() const { return !tool_calls.empty(); }
};

// Serialize a message to the OpenAI Chat-Completions wire form.
Json message_to_json(const Message& m);

// Parse a wire message (dict form) back into the model.
Message message_from_json(const Json& j);

// THE WIRE INVARIANT: exactly one system message, and it is index 0.
//
// A chat template is free to refuse anything else, and some do: Qwen3.5's raises "System message
// must be at the beginning." for any system role past the first (tokenizer.chat_template line 83),
// which llama-server reports as HTTP 500 — the whole turn is lost. The harness has a legitimate
// use for system-role text mid-conversation (plan revisions, compression notices) and those are
// authored as hidden user items now, but a rule held only by convention is one refactor away from
// returning. So the payload is normalized here, on the way to the wire: every system message's
// content is merged, in order, into a single head message; if the list had none, the merged text
// becomes the head. Returns how many messages were merged away (0 = the list was already valid,
// which is the normal case and costs one scan).
std::size_t collapse_system_messages(std::vector<Message>& msgs);

// Lift the [[IMAGE <sha256> <mime> <base64>]] payloads a tool result embeds
// onto the message (where message_to_json ships them as image parts) and cut
// them out of the text, so token accounting, the tape and compression stay
// text-honest: the transcript keeps only the handler's sentence — path, size,
// digest — and the digest is the recovery path back to the file.
void extract_tool_images(Message& m);

// Strip image parts for a server that cannot decode them (its /props says so): the wire
// would carry data URLs the server 400s on, or silently mis-renders. Works on a copy — the
// transcript keeps its ImageRefs, so a restart of the server with vision re-arms them without
// a re-read of the files. Each message that loses images gets an omission marker appended to
// its text, so the model knows a picture was there and where its digest lives (the text side
// extract_tool_images left). Returns how many image parts were dropped (0 = nothing to do).
std::size_t drop_image_parts(std::vector<Message>& msgs);

}  // namespace core
}  // namespace dd
