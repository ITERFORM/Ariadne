#pragma once
// dd/agent/tape_window.hpp — one agent's tape window: the transcript it sends,
// and the direct adjustment that keeps it inside the server's window.
//
// The engine rebases a whole epoch at once, and an agent with one survives a
// server refusal for the window: the epoch is cut and the shorter payload goes
// back out. An agent without one -- a delegate child -- had no epoch to wait for
// and died on the refusal itself (HTTP 400 at the window's edge, the turn's work
// lost), after every call had re-sent the whole transcript and every pool
// eviction had re-prefilled it. This window is adjusted in place instead, and
// the adjustment is direct: the steps the transcript has moved past collapse to
// the line that names what they ran, the live tool group and the question in
// flight stay, and the shorter transcript goes back out. No epoch is written and
// nothing in front of the window is rewritten -- the prefix the server holds is
// an exact extension of itself.
//
// The adjustment is bounded: the standing prompt, the question and the live tool
// group never collapse, so a window made of nothing but those gives nothing back
// and the refusal stands. Once a refusal has taught the window its size, the
// loop can keep it inside it before the wall instead of after (keep_within).
//
// Ownership: the window owns the transcript it adjusts. The loop pushes through
// it and reads the payload from it; nothing else holds the messages.
#include <cstddef>
#include <string>
#include <vector>

#include "dd/core/message.hpp"

namespace dd::agent {

class TapeWindow {
public:
    TapeWindow() = default;

    void push(core::Message m);
    const std::vector<core::Message>& payload() const { return items_; }
    std::size_t size() const { return items_.size(); }

    // The server refused the prompt for its window: read the refusal. True when
    // the error is one the parser knows and a window was read out of it; the
    // window is then sized and keep_within() can act before the next refusal.
    bool on_refusal(const std::string& what);

    long window() const { return window_; }   // what the server holds; 0 until a refusal says
    long prompt_seen() const { return prompt_seen_; }   // the server's count of the prompt it refused
    long estimate() const;                    // the window's own prompt estimate, chars over four

    // Direct adjustment: collapse the steps the window has moved past into the
    // line that names what they ran. True when the window gave anything back.
    bool adjust();

    // The window keeps itself inside the size a refusal taught: once it is over
    // the limit the past collapses before the wall instead of after it. False
    // when there is nothing to give, or the window is not yet sized.
    bool keep_within();

private:
    // The limit a sized window aims under: the server's window less the room an
    // answer needs (a refusal at the edge means the prompt left none).
    long limit() const;

    std::vector<core::Message> items_;
    long prompt_seen_ = 0;
    long window_ = 0;
};

// The server's refusal for the window, parsed. Three shapes are known:
//   limbo's K/V pool: "the prompt needs N positions ... the K/V pool holds M
//                     positions in all and the other slots take X of them"
//   limbo's window:   "the prompt has N tokens, the context holds M"
//   a provider's:     "request exceeds the context window: prompt (N tokens)
//                     ... in the context (M)"
// True when a window was read; *prompt and *window are then the counts.
bool parse_window_refusal(const std::string& what, long* prompt, long* window);

}  // namespace dd::agent