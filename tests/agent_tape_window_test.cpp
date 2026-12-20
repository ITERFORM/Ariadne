// tests/agent_tape_window_test.cpp — the loop's tape window: the server's refusal for the
// window is read, and the window adjusts itself in place (the past collapses, the question and
// the live tool group stay). No engine, no epoch, no full rewrite.
#include "dd/agent/tape_window.hpp"

#include <iostream>
#include <string>
#include <vector>

#include "dd/core/message.hpp"

using namespace dd;
using dd::agent::TapeWindow;
using dd::agent::parse_window_refusal;

static int failures = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            ++failures;                                                      \
            std::cerr << "FAIL: " << #cond << " @ " << __LINE__ << "\n";     \
        }                                                                    \
    } while (0)

static core::Message msg(const std::string& role, const std::string& content) {
    core::Message m;
    m.role = role;
    m.content = content;
    return m;
}

static core::Message ask(const std::string& id, const std::string& tool) {
    core::Message m = msg("assistant", "");
    core::ToolCall tc;
    tc.id = id;
    tc.name = tool;
    tc.arguments = "{}";
    m.tool_calls.push_back(tc);
    return m;
}

static core::Message result(const std::string& id, const std::string& content) {
    core::Message m = msg("tool", content);
    m.tool_call_id = id;
    return m;
}

// ---- the server's refusal, parsed ----
static void test_parse_window_refusal() {
    long p = 0, w = 0;

    // limbo's K/V pool.
    CHECK(parse_window_refusal(
        "the prompt needs 5888 positions, the K/V pool holds 4096 positions in all and the other "
        "slots take 1024 of them",
        &p, &w));
    CHECK(p == 5888 && w == 4096);

    // limbo's window refusal.
    CHECK(parse_window_refusal("the prompt has 16384 tokens, the context holds 8192 tokens\n\nTrim "
                               "the conversation and try again.",
                               &p, &w));
    CHECK(p == 16384 && w == 8192);

    // A provider's.
    CHECK(parse_window_refusal(
        "Error code: 400 - {'error': {'message': 'request exceeds the context window: prompt "
        "(20000 tokens) + 512 completion tokens in the context (16384)'}}",
        &p, &w));
    CHECK(p == 20000 && w == 16384);

    // Not a window refusal.
    CHECK(!parse_window_refusal("connection reset by peer", &p, &w));
    CHECK(!parse_window_refusal("", &p, &w));

    std::cout << "parse_window_refusal ok\n";
}

// ---- the window adjusts in place ----
static void test_adjust_collapses_the_past() {
    TapeWindow tw;
    tw.push(msg("user", "do the thing"));          // the question (floor)
    tw.push(ask("c1", "run_terminal"));            // history group 1
    tw.push(result("c1", "done"));
    tw.push(ask("c2", "read_file"));               // history group 2
    tw.push(result("c2", "contents"));
    tw.push(ask("c3", "list_dir"));                // the live group
    tw.push(result("c3", "listing"));

    CHECK(tw.size() == 7);
    CHECK(tw.adjust());

    // The question stays, the two history groups collapse to one line, the live group stays.
    const auto& p = tw.payload();
    CHECK(p.size() == 4);
    CHECK(p[0].role == "user" && p[0].content == "do the thing");
    CHECK(p[1].role == "user");                       // the line that names what ran
    CHECK(p[1].content.find("run_terminal") != std::string::npos);
    CHECK(p[1].content.find("read_file") != std::string::npos);
    CHECK(p[2].role == "assistant" && p[2].tool_calls.size() == 1 && p[2].tool_calls[0].id == "c3");
    CHECK(p[3].role == "tool" && p[3].tool_call_id == "c3");
    std::cout << "adjust collapses the past ok\n";
}

// ---- the floor never collapses ----
static void test_adjust_is_bounded() {
    TapeWindow tw;
    tw.push(msg("user", "do the thing"));          // the question
    tw.push(ask("c1", "run_terminal"));            // the live group
    tw.push(result("c1", "done"));

    // Nothing but the question and the live group: there is no past to collapse.
    CHECK(!tw.adjust());
    CHECK(tw.size() == 3);

    // A window made only of anchors gives nothing back either.
    TapeWindow tw2;
    tw2.push(msg("user", "question"));
    tw2.push(msg("user", "steering note"));        // an anchor, not history
    CHECK(!tw2.adjust());
    CHECK(tw2.size() == 2);
    std::cout << "adjust is bounded ok\n";
}

// ---- keep_within acts before the wall, once the window is sized ----
static void test_keep_within() {
    TapeWindow tw;
    // Unsized: keep_within does nothing (no refusal has taught it the size yet).
    tw.push(msg("user", std::string(5000, 'x')));
    for (int i = 0; i < 5; ++i) {
        tw.push(ask("c" + std::to_string(i), "run_terminal"));
        tw.push(result("c" + std::to_string(i), std::string(2000, 'y')));
    }
    CHECK(!tw.keep_within());   // unsized -> false

    // A refusal sizes the window and the estimate is over the limit.
    CHECK(tw.on_refusal("the prompt needs 9000 positions, the K/V pool holds 4096 positions in all"));
    CHECK(tw.window() == 4096);
    const std::size_t before = tw.size();
    CHECK(tw.keep_within());                 // over the limit -> collapses
    CHECK(tw.size() < before);
    CHECK(tw.payload()[0].content == std::string(5000, 'x'));   // the question survives
    // Now under the limit: keep_within is a no-op.
    CHECK(!tw.keep_within());
    std::cout << "keep_within ok\n";
}

int main() {
    test_parse_window_refusal();
    test_adjust_collapses_the_past();
    test_adjust_is_bounded();
    test_keep_within();
    if (failures) {
        std::cerr << failures << " tape-window failure(s)\n";
        return 1;
    }
    std::cout << "all tape-window tests passed\n";
    return 0;
}