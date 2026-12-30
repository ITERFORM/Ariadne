#pragma once
// dd/ui.hpp — dd_tui's screen: a fixed-geometry panel layout in the active
// skin, painted into a cell grid and blitted as minimal-diff truecolor ANSI.
//
//   Canvas — cell grid: UTF-8 in, wide-char aware, boxes with titled borders.
//   Frame  — Canvas + the last presented grid; present() emits changed cells.
//   Theme  — palette, spinner, branding from <home>/skins/<skin>.yaml.
//   Scene  — transcript cards + telemetry laid out as transcript | sidebar
//            over a prompt box and a status row. The same cards print inline
//            when there is no tty.
//
// Threads: no locks, and no queue — not even a lock-free one. A queue allocates
// a node per push, so an event queue made every streamed token an allocation.
// Feed calls (user/say/tool_*/note/llm_*/turn_*) publish a payload into a fixed
// slot and may come from any thread, the tool workers included; a streamed
// card's text is not an event at all, it lands in a fixed slot of bytes that
// only the streaming thread fills. Either way a hand-off is one atomic word:
// published by a release store, claimed by a CAS on the exact word the claimer
// read. The render thread owns every piece of scene state and drains both
// rings at the top of present()/drain_inline(). A publish the ring refuses is
// counted, never dropped quietly: dropped_events()/dropped_live_bytes().

#include <array>
#include <filesystem>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
#include "dd/core/history.hpp"
#include "dd/core/slot_ring.hpp"

namespace dd {
namespace ui {

// Colours are 0xRRGGBB tagged with bit 24; kNone is the terminal's default.
inline constexpr uint32_t kNone = 0;
constexpr uint32_t rgb(uint32_t hex) { return (hex & 0xFFFFFFu) | 0x1000000u; }
uint32_t mix(uint32_t a, uint32_t b, double t);

inline constexpr uint32_t kBold = 1, kDim = 2, kItalic = 4, kUnder = 8, kStrike = 16;

// The copy badge on a box's top-right corner: one cell, so a swap for another glyph is this line.
inline constexpr char32_t kCopyGlyph = U'⧉';

// A badge inside a card (a code block's corner): the cell it sits on, in the card's canvas, and what it copies.
struct CopySpot {
    int x = 0, y = 0;
    std::string text;
};

// All-uint32, no padding: a Cell is 16 bytes the diff kernels compare as
// four dwords (ui_simd.hpp).
struct Style {
    uint32_t fg = kNone, bg = kNone, at = 0;
    bool operator==(const Style& o) const { return fg == o.fg && bg == o.bg && at == o.at; }
};

// ch == 0 marks the right half of a wide glyph.
struct Cell {
    char32_t ch = U' ';
    Style st;
    bool operator==(const Cell& o) const { return ch == o.ch && st == o.st; }
};
static_assert(sizeof(Cell) == 16 && std::has_unique_object_representations_v<Cell>);

int cp_width(char32_t cp);
int text_width(const std::string& s);
std::u32string from_utf8(const std::string& s);
std::string to_utf8(const std::u32string& s);
// Word-wrap to `width` columns; max_rows > 0 cuts with an ellipsis.
std::vector<std::string> wrap(const std::string& s, int width, int max_rows = 0);
// One line, at most `width` columns, ellipsis when cut.
std::string clip(const std::string& s, int width);
std::string sgr(const Style& st, bool truecolor);

class Canvas {
public:
    Canvas(int w = 0, int h = 0);
    int w() const { return w_; }
    int h() const { return h_; }

    void put(int x, int y, char32_t ch, Style st);
    // Writes until max_w columns (-1: canvas edge); returns columns used.
    int text(int x, int y, const std::string& s, Style st, int max_w = -1);
    // Per-column gradient a -> b -> c.
    int gradient(int x, int y, const std::string& s, uint32_t a, uint32_t b, uint32_t c, uint32_t at = 0);
    void fill(int x, int y, int w, int h, Style st, char32_t ch = U' ');
    // Every cell that names no background of its own takes this one.
    void ground(uint32_t bg) { for (Cell& c : cells_) if (c.st.bg == kNone) c.st.bg = bg; }
    void box(int x, int y, int w, int h, Style border, bool rounded = true);
    // "┤ label ├" set into a border row; returns columns used.
    int title(int x, int y, const std::string& label, Style label_st, Style border);
    int title_right(int right, int y, const std::string& label, Style label_st, Style border);
    void blit(const Canvas& src, int sy, int dx, int dy, int rows);
    const Cell& at(int x, int y) const { return cells_[idx(x, y)]; }
    std::string row_text(int y) const;
    std::string to_ansi(bool color, bool truecolor) const;  // rows as printed lines

protected:
    int w_ = 0, h_ = 0;
    std::vector<Cell> cells_;
    size_t idx(int x, int y) const { return static_cast<size_t>(y) * static_cast<size_t>(w_) + static_cast<size_t>(x); }
    Cell& ref(int x, int y) { return cells_[idx(x, y)]; }
};

class Frame : public Canvas {
public:
    Frame(int w, int h);
    void invalidate() { full_ = true; }
    std::string present(bool truecolor);

private:
    std::vector<Cell> prev_;
    bool full_ = true;
};

using core::SlotRing;

// A code token's kind. The name is a colouring question, not a parse: the harness never decides
// what a word means, it asks the language's file which kind that word is (see Grammar).
enum class CodeTok { Keyword, Type, Builtin, Func, String, Number, Comment };

struct Theme {
    uint32_t border = rgb(0xB026FF), title = rgb(0xF000FF), accent = rgb(0xDA70D6),
             dim = rgb(0x7200A8), text = rgb(0xF2E9FF), hot = rgb(0xFF4DFF),
             label = rgb(0xC800FF), ok = rgb(0x39FFB6), error = rgb(0xFF4F81),
             warn = rgb(0xFFE66D), gold = rgb(0xFFBF00), prompt = rgb(0xF2E9FF),
             input_rule = rgb(0xB026FF), response = rgb(0xD000FF),
             session_label = rgb(0xFF66E8), session_border = rgb(0x7200A8),
             status_bg = rgb(0x10051C), select_bg = rgb(0x291044), muted = rgb(0x8A7AA8);
    // The surface's own ground. kNone — the default — leaves the terminal's background to the
    // terminal; a palette that claims a ground paints every cell on it.
    uint32_t bg = kNone;
    // The code palette. A patch or a fenced block has to read as structure at a glance, and
    // one grey run cannot say which line was added, which was removed, and which is a hunk.
    // Defaults only: a skin overlays them exactly as it overlays every other colour.
    uint32_t code_kw = rgb(0xFF5FD8), code_ty = rgb(0x7FE3FF), code_str = rgb(0xFFBF00),
             code_num = rgb(0xFF9A57), code_cmt = rgb(0x7200A8), code_fn = rgb(0x39FFB6),
             diff_add = rgb(0x45F5B0), diff_del = rgb(0xFF5C7E), diff_hunk = rgb(0xFFE66D),
             diff_add_bg = rgb(0x123024), diff_del_bg = rgb(0x2E1022),
             diff_hunk_bg = rgb(0x241C10);
    // Which code token kinds the skin set explicitly (colors.code_*). A skin's own line outranks
    // a language file — the skin is the operator's claim about colour, the file is a claim about
    // structure — and a struct default outranks neither. The values live in the theme's code_*
    // fields, moved only if this screen cannot show them.
    std::vector<CodeTok> skin_codes;
    bool skin_set(CodeTok tok) const;
    // The palette's own hue for a token kind -- the fallback a grammar file or an achromatic skin
    // claim drops back to when this terminal cannot show what was declared. Builtin shares the type
    // hue, exactly as paint_row passes it as that kind's default.
    uint32_t code_hue(CodeTok tok) const;
    // How many hues the palette had to move at load because this skin made them unreadable —
    // white on white is a colour choice, and an unreadable one is not a fact worth painting.
    int palette_fixed = 0;
    std::vector<std::pair<std::string, std::string>> wings = {
        {"⟪◉", "◉⟫"}, {"⟪◈", "◈⟫"}, {"⟪⬡", "⬡⟫"}, {"⟪◌", "◌⟫"}, {"⟪⦿", "⦿⟫"}};
    std::vector<std::string> verbs = {"weaving synapses", "firing neurons", "mapping the maze",
                                      "consulting the archives", "following the corridor"};
    std::string agent_name = "Ariadne", response_label = "⟁ ARIADNE ⟁",
                prompt_symbol = "◇ ❯ ", welcome = "⟁ The maze opens. The cortex remembers.",
                goodbye = "⟁ The doors close. The maze remains.";

    // Built-in neural palette overlaid by the skin file; a missing or
    // unreadable file leaves the defaults.
    static Theme load(const std::string& skin_yaml);
    // A second built-in palette with the same field set end to end: a dark ground, deep
    // structure hues, bright leads, warm accents, muted recessives, and a surface ground
    // (bg). Selectable at runtime through set_theme().
    static Theme sable();
    // The palettes this build carries without a file. Each is a complete Theme with the same
    // field set, reconciled before it leaves here, so every one of them is readable on every
    // screen. An unknown name leaves `out` untouched and returns false.
    static bool built_in(const std::string& name, Theme* out);
    // The names built_in() accepts, roster order. The skin file lookup uses the same names:
    // a file in <home>/skins/ outranks a built-in of the same name; a built-in needs no file.
    static const std::vector<std::string>& built_in_names();
    // The contrast pass, separate from parsing: a palette is measured whether it came from a skin
    // file or from the struct's own defaults, because the defaults are colours too and a shipped
    // hue this screen cannot show is the same defect as a skin that asks for one. Idempotent —
    // a palette already clear moves nothing and reports 0 fixed.
    void reconcile();

    // WCAG relative luminance and contrast ratio, over the theme's own 0xRRGGBB-tagged colours.
    static double luminance(uint32_t c);
    static double contrast(uint32_t a, uint32_t b);

    // Push a hue away from the body text until it is distinguishable from it, keeping the hue.
    // The terminal's background is not the theme's property, so the skin's own text colour is
    // the claim about what is readable there — and a token that cannot be read is not painted.
    uint32_t readable(uint32_t fg) const;
};

// A language's colouring rules, read off disk as data. The harness ships no language table:
// which word is a keyword is a fact about the language, and a fact the operator and the model
// can edit in the skill file without a rebuild.
struct Grammar {
    std::string name;
    std::vector<std::string> aliases;                       // py -> python, c++ -> cpp
    std::vector<std::string> keywords, types, builtins;     // sorted and deduped at load
    std::vector<std::string> line_comment;                  // "//", "#", "--"
    std::vector<std::pair<std::string, std::string>> block_comment;   // /* */ pairs
    std::vector<std::string> preproc;                       // "#": a word after it reads as a keyword
    std::vector<std::string> quotes;                        // "\"", "'" — one line only
    bool numbers = true;
    bool keys_are_types = false;   // json/toml/yaml: a quoted word before ':' is a key
    bool capital_is_type = true;   // a Capitalized word reads as a type; false where that lies (js, python)
    // The body this language describes is a patch: +/- are additions and deletions, @@ is a hunk.
    // A fence that names it colours by those rules; every other fence leaves a '-' as punctuation,
    // because a minus inside python is a subtraction. Declared in the grammar file, never here.
    bool diff_rules = false;
    std::vector<std::pair<CodeTok, uint32_t>> colors;
    uint32_t color(CodeTok t, uint32_t fallback) const;
};

// A fence with no language tag, and a body that is not a fence at all: strings, numbers and
// comments are facts in every language. No keyword is claimed for any of them.
const Grammar& generic_grammar();

// Which hue a token kind gets: the skin's own line first, then the language file, then the
// palette default. kNone from a file means it pinned nothing.
uint32_t code_color(const Theme& th, const Grammar& g, CodeTok t, uint32_t def);

// The languages a fence may name. Loaded once at boot from every highlight.yaml under the skill
// roots, so a language the model adds with edit_file colours the next run's transcript.
class GrammarSet {
public:
    void add(Grammar g);
    const Grammar* find(const std::string& lang) const;   // normalized; nullptr on no match
    size_t languages() const { return langs_.size(); }
    std::vector<std::string> names() const;
    const std::vector<std::string>& sources() const { return sources_; }
    // How many of this set's hues the contrast pass moved against the skin's ground. Reported on
    // the status row, not swallowed: a palette that had to move is a fact the operator is owed.
    int moved_hues() const { return fixed_; }
    static GrammarSet from_yaml(const std::string& text, const std::string& origin);
    static GrammarSet load(const std::vector<std::filesystem::path>& roots);  // walks for highlight.yaml
    // Move a hue no terminal can show on this skin's ground. Counted, because a palette that had
    // to move is a fact worth saying rather than a bug worth hiding.
    void reconcile(const Theme& th);
private:
    std::vector<Grammar> langs_;
    // How many hues the contrast pass moved across all the loaded grammars — the same honesty
    // rule the theme's palette follows, counted separately because a skin and a grammar are two
    // different authors of the same screen.
    int fixed_ = 0;
    std::vector<std::string> sources_;
};

// A body's colouring state, carried across the rows of one card. A fence toggles on a ```
// row; a diff body colours +/- rows instead of leaving them the body's grey. Both are facts
// about the body, not guesses about the row: a '-' that opens a prose bullet is a bullet, and
// calling it a deletion is the lie this state machine exists to refuse.
struct CodeCtx {
    bool diff_body = false;
    bool fence = false;
    // Rows an open hunk header still claims. `@@ -a,b +c,d @@` promises at most b + c rows
    // (a context line is counted on both sides), so a header is a contract on the rows after it,
    // not evidence about the whole body: a '-' past the contract is nobody's deletion.
    int hunk_rows = 0;
    const GrammarSet* set = nullptr;   // the languages a fence tag can name
    const Grammar* lang = nullptr;     // the language the open fence declared
    // A block a previous row opened and did not close -- a triple-quoted string, a /* comment --
    // and what closes it. Without it a docstring's second row reads as code, and every `is`,
    // `and` and apostrophe in its prose lights up as a keyword or a string.
    std::string carry;
    bool carry_string = false;   // the open block is a string (else a comment)
};
struct Span { std::string text; Style st; };

// One row -> styled runs. The runs concatenate back to the row exactly (tests hold that), so
// colouring can never rewrite what the model wrote.
std::vector<Span> highlight_row(const std::string& row, const Theme& th, CodeCtx& ctx);

// Whether the body carries diff or patch markers at all. +/- colouring is only honest when it
// does, so this is scanned once per body rather than once per row.
bool looks_like_diff(const std::string& body);

// Whether the body carries markdown structure a patch never carries: an ATX heading at column
// zero, a pipe-table row or separator, **emphasis**, or a [link](url). looks_like_diff asks it
// first: the dispatch is one question — bare patch or prose — and markdown answers it, so a
// hyphen bullet carrying code punctuation no longer paints a whole Say card as a patch.
bool looks_like_markdown(const std::string& body);

// Paints one row as runs and returns the columns used. A diff stripe runs to max_w: a stripe
// cut short reads as a line that ended, which is a claim about the file that is not true.
int paint_row(Canvas& c, int x, int y, const std::string& row, const Theme& th, CodeCtx& ctx,
              const Style& base, int max_w = -1);

// Wire is the accounting line a call leaves at /verbose verbose: what answered, what the sends
// cost, the prompt and how much of it was cached. It exists only in that mode, so a normal run
// keeps the same transcript it always had.
// An Art card paints itself: rows of styled runs for the width the pane has now.
enum class Kind { User, Say, Tool, Note, Error, Rule, Reason, Memory, Wire, Art };
using Painter = std::function<std::vector<std::vector<Span>>(int width)>;
// How reasoning cards show: a fixed-height live tail, every line, or one line.
enum class ReasonView { Tail, Full, Hide };

// /reasoning takes a view word or, as before, an effort level. The word list lives here once: the
// completion palette in dd_tui offers exactly these, and the dispatcher accepts exactly these, so
// the two cannot drift. A word outside this set is never a view — it goes to the level handler or
// gets reported, and never changes the pane.
inline const char* const kReasonViewWords[] = {"show", "tail", "full", "hide"};
inline bool is_reason_view_word(const std::string& w) {
    for (const char* v : kReasonViewWords) if (w == v) return true;
    return false;
}
inline ReasonView reason_view_from_word(const std::string& w) {
    return w == "full" ? ReasonView::Full : w == "hide" ? ReasonView::Hide : ReasonView::Tail;
}
inline const char* reason_view_label(ReasonView v) {
    return v == ReasonView::Full ? "shown in full" : v == ReasonView::Hide ? "hidden" : "shown as a live tail";
}
// How much a card shows: Minimal folds a card to its headline, Normal is the
// default glance, Verbose opens arguments, results, reasoning and accounting.
enum class Verbosity { Minimal, Normal, Verbose };

// The words that set verbosity, from the three places that set it: display.verbose in config,
// DD_VERBOSE in the environment, and /verbose at runtime. The list lives here once so the
// completion palette, the dispatcher and the startup cannot drift apart — the same contract
// kReasonViewWords holds for /reasoning. `1`/`0` and their boolean spellings are in the set
// because an environment variable is read as a flag by whoever writes it: DD_VERBOSE=1 matched
// nothing and left the configured level alone, and /verbose 1 fell through to Normal while
// reporting "verbose normal", which dropped a level the caller never asked to drop and described
// a change that had not happened. A word outside this set is not a level: it changes nothing and
// is reported.
inline const char* const kVerbosityWords[] = {
    "off", "quiet", "minimal", "0", "false", "no",
    "normal", "mid", "default",
    "1", "true", "yes", "on", "full", "verbose"};
inline bool is_verbosity_word(const std::string& w) {
    std::string lw;
    for (char c : w) lw.push_back(c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c);
    for (const char* v : kVerbosityWords) if (lw == v) return true;
    return false;
}
inline Verbosity verbosity_from_word(const std::string& w) {
    std::string lw;
    for (char c : w) lw.push_back(c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c);
    if (lw == "off" || lw == "quiet" || lw == "minimal" || lw == "0" || lw == "false" || lw == "no")
        return Verbosity::Minimal;
    if (lw == "1" || lw == "true" || lw == "yes" || lw == "on" || lw == "full" || lw == "verbose")
        return Verbosity::Verbose;
    return Verbosity::Normal;
}
inline const char* verbosity_label(Verbosity v) {
    return v == Verbosity::Minimal ? "off" : v == Verbosity::Verbose ? "on" : "normal";
}
enum class Run { Pending, Running, Ok, Failed };

// A turn recall as its card shows it: one row per memory the block carries.
struct MemoryRow {
    char kind = 'r';   // 'r' recalled, 'l' linked in the graph, 'f' extracted fact, 'e' earlier turn
    long id = 0;
    std::string label, text;
    double score = 0;
};
struct RecallView {
    std::vector<MemoryRow> rows;
    std::string meta, skill;   // the one-line summary; the skill offered, if any
};

struct Entry {
    Kind kind = Kind::Note;
    std::string text;        // body; for a tool: its JSON arguments
    std::string name;        // tool name
    std::string call_id;     // tool_call id
    std::string result;      // tool result
    Run run = Run::Pending;
    bool resolved = false;   // tool: result attached; streamed say/reason: call ended
    double ms = 0;           // tool runtime / llm latency
    std::string clock;       // HH:MM:SS
    uint64_t token = 0;      // tool_begin token
    long n = 0;              // tokens on this card: every run's estimate added, then the endpoint's real number
    unsigned ver = 0;
    std::shared_ptr<const RecallView> recall;   // memory card
    std::shared_ptr<const Painter> art;         // art card
};

struct LlmStats {
    double latency_ms = 0, gen_tps = 0, pp_tps = 0;
    long prompt_tokens = 0, completion_tokens = 0, cached_tokens = 0;
    int attempts = 1;   // sends this call needed; shown only when the endpoint made it re-send
    // The wire, for /verbose verbose: what answered, what the sends cost in wall clock, and the
    // response headers that are not transport plumbing. Zero/empty on a hand-made LlmStats.
    long status = 0, first_status = 0;
    double waited_ms = 0, last_wait_ms = 0;
    long retry_after_s = 0;
    std::string headers;
};

// The context tape as the sidebar shows it (dd/context TapeStats, flattened).
struct TapeView {
    bool on = false;
    int epoch = 0, visible = 0, deferred = 0, main_slot = 0;
    long history = 0, tape = 0, tokens = 0, rebase_at = 0, prompt = 0, reused = 0;
    long window = 0, high_at = 0, fast_layer = 0;   // the watermarks the rebase point is cut from
    int plan_rev = 0, rebases = 0, rebases_skipped = 0;
    bool plan_anchored = false;
    std::string rebase_last;   // the last rebase decision, one line
    std::string level = "ok", prep, server;
    bool maze = false;
    unsigned long long soaked = 0, soak_queue = 0, spooled = 0, unledgered = 0;
    int steered = 0;   // prompts folded into the running turn at round boundaries
    long ledger = 0, edges = 0;   // this session's nodes and edges in the graph
};

// The work ledger the model keeps with the todo tool, as the sidebar shows it.
struct PlanView {
    enum Marker : uint8_t { Pending, Active, Done, Dropped };
    std::vector<std::pair<Marker, std::string>> items;   // the model's own order
    int open = 0, total = 0;
};

struct Info {
    std::string model, endpoint, effort = "default";
    int tools = 0, max_turns = 0;
    int langs = 0;   // languages the transcript's fences can name, from the skill tree
    long n_ctx = 0;
    std::vector<std::string> sources;  // "mazemaker 34", "local 4"
};

// The accounting line one call leaves at /verbose verbose (Kind::Wire): what answered, what the
// sends cost in wall clock, the prompt and how much of it the server already held, and where the
// tape and the ledger stood. Pure -- the caller hands over what it measured -- so the line can be
// tested without a terminal.
std::string wire_line(const LlmStats& s, const TapeView& tape, long in_total, long out_total, long cached_total);

// The panel's tabs. The tab bar is the top border of the main panel.
enum class Tab { Chat, Cpp, Agents, Sessions, Options };
inline constexpr int kTabCount = 5;

// One delegate child as the Agents tab shows it (dd_tui maps tools::ChildView onto this).
struct AgentLane {
    long serial = 0;
    int batch = 0, task = 0, depth = 0;
    char state = 'r';   // r running, d completed, f failed, k killed
    int calls = 0;
    long in_tok = 0, out_tok = 0;
    double ms = 0;
    std::string goal, now;
};

// The engine's own view, polled off its /slots and /metrics (llama-server shaped; Limbo answers both).
struct EngineSlot {
    int id = 0;
    bool busy = false;
    long n_past = 0, n_ctx = 0;
};
struct EngineView {
    bool ok = false;
    bool stale = false;   // the last poll got no answer in time: this is the last good one, age_s old
    double age_s = 0;
    std::string error, model, build;
    long n_ctx = 0;
    std::vector<EngineSlot> slots;
    double tps = 0;   // generated tokens per second over the last poll
    std::vector<double> hist;   // oldest first
    long gen_total = 0, prompt_total = 0, requests = 0, processing = 0, deferred = 0;
    long checkpoints = 0, adoptions = 0, preempted = 0;
};

class Scene {
public:
    explicit Scene(Theme th);

    // The languages the transcript's fences may name; loaded from the skill tree at boot.
    void set_grammars(GrammarSet g);
    const GrammarSet& grammars() const { return grammars_; }

    // ---- feed side: posts an event, any thread ----
    void set_info(const Info& info);
    void set_max_turns(int n);
    void user(const std::string& text);
    void say(const std::string& text);
    // A help page: markdown on an answer card titled `title` (/tools, /<server>); copyable like any answer.
    void doc(const std::string& title, const std::string& markdown);
    void tool_call(const std::string& id, const std::string& name, const std::string& args);
    uint64_t tool_begin(const std::string& name);   // binds to the first pending call of that name
    void tool_end(uint64_t token, double ms, bool ok);
    void tool_result(const std::string& id, const std::string& text);
    void note(const std::string& text);
    void art(Painter paint);
    void recalled(const RecallView& v);   // a memory card
    void error(const std::string& text);
    void clear();
    void llm_begin();
    // Streamed thinking / streamed answer. A delta is not an event: its bytes go into a fixed
    // slot the streaming thread owns alone, and the render thread claims it. Nothing is
    // allocated per token; a delta the ring refuses is counted, not dropped quietly.
    void llm_reasoning(const std::string& delta);
    void llm_content(const std::string& delta);
    void llm_end(const LlmStats& s);
    void set_effort(const std::string& label);
    void set_tape(const TapeView& t);
    void set_plan(const PlanView& p);   // the todo ledger; empty clears the panel
    void recall(bool active);                       // the turn's recall is running
    void turn_begin();
    void turn_end();

    // ---- render side: the owning thread only ----
    void set_input(const std::u32string& line, size_t cursor, const std::string& hint);
    void scroll(int rows);              // + = older
    void scroll_end() { scroll_ = 0; }
    // The tools box in the sidebar scrolls on its own: a wheel over it moves the list, not the transcript.
    bool over_tools(int col, int row) const {
        return tools_box_.h > 0 && col >= tools_box_.x && col < tools_box_.x + tools_box_.w &&
               row >= tools_box_.y && row < tools_box_.y + tools_box_.h;
    }
    void scroll_tools(int rows) { tools_scroll_ = std::max(0, tools_scroll_ + rows); }   // + = older calls
    // A click on a card's corner badge: that card's raw text, unwrapped and without borders (nullopt when the
    // cell is no badge). The badge flashes a check mark for a moment. Render thread.
    std::optional<std::string> copy_at(int col, int row);
    std::string entry_text(size_t i) const;   // what a card's badge copies
    void set_reason_view(ReasonView v) { view_ = v; }
    ReasonView reason_view() const { return view_; }
    void set_verbosity(Verbosity v) { verb_ = v; }
    Verbosity verbosity() const { return verb_; }
    void redraw() { invalidate_all(); }

    // ---- tabs (render thread) ----
    Tab tab() const { return tab_; }
    void set_tab(Tab t) { tab_ = t; agents_scroll_ = 0; }
    void tab_step(int d) { set_tab(static_cast<Tab>(((static_cast<int>(tab_) + d) % kTabCount + kTabCount) % kTabCount)); }
    // A click: on a tab in the border, or on an agent tile (zoom in/out). True when it was one of those.
    bool click(int col, int row);
    // A wheel over the Agents tab scrolls its tiles; true when it did.
    bool wheel(int rows);
    // The Options tab: the cursor, and a change to the setting under it.
    void options_move(int d);
    void options_change(int d);
    void set_agents(std::vector<AgentLane> v) { agents_ = std::move(v); }
    void set_engine(EngineView v) { engine_ = std::move(v); }
    bool animating() const;   // something on screen moves by itself: the frame rate stays up
    // Set by the owner: the display level and the log level move together (as /verbose does).
    std::function<void(Verbosity)> on_verbosity;
    // The skin slider (Options tab): the roster in cycle order, the current index, and the owner's
    // apply callback. The owner fills these once at startup; options_change() cycles the row and
    // calls on_skin with the new name — file skin first, then the build's roster, the boot's order.
    std::vector<std::string> skin_roster_;
    int skin_cur_ = 0;
    std::function<void(const std::string&)> on_skin;
    bool sidebar_hidden() const { return sidebar_off_; }

    // Drop every cached card block: geometry changed around the cards, so
    // all of them must go through render() again.
    void invalidate_all() {
        if (!frame_) return;
        frame_->invalidate();
        for (auto& c : cache_) c.tw = -1;
    }
    // One synchronized frame: changed cells + cursor at the prompt; empty
    // when nothing changed.
    std::string present(int cols, int rows, bool truecolor);
    // Cards completed since the last call, as printed lines (no tty).
    std::string drain_inline(int width, bool color, bool truecolor);
    std::string row_text(int y) const;  // last presented frame, plain text
    size_t live_text_bytes() const;     // bytes held by the streaming reasoning/answer cards (render thread, after present())
    // Publishes the rings turned away: lifecycle events that found the event ring full, and
    // streamed bytes that found a stream ring full. Both are named in the reply, never lost
    // without a number attached.
    uint64_t dropped_events() const;
    uint64_t dropped_live_bytes() const;
    const Theme& theme() const { return th_; }
    // The palette may be replaced at runtime. On replacement, as with loading a skin, every
    // cached card is dropped and the frame is invalidated, so the whole surface — not merely
    // later cards — re-renders in the new palette. Reconciled here as well. The owning render
    // thread is the only setter after boot.
    void set_theme(Theme t) { t.reconcile(); th_ = std::move(t); invalidate_all(); }

    static constexpr int kSidebarW = 34, kCardMaxW = 112, kMinCols = 60, kMinRows = 14, kReasonRows = 6, kStripKeep = 8;

private:
    using clock = std::chrono::steady_clock;
    // Everything but the streamed text: a delta is bytes in a stream slot, not an event.
    enum class Ev : uint8_t { Info, MaxTurns, User, Say, ToolCall, ToolBegin, ToolEnd, ToolResult,
                              Note, Error, Clear, LlmBegin, LlmEnd, Effort,
                              Tape, Recall, Memory, TurnBegin, TurnEnd, Plan, Art };
    struct Event {
        Ev ev = Ev::Note;
        uint64_t stamp = 0;      // order_ stamp: where this event sits against the streamed runs
        std::string a, b, c;
        uint64_t token = 0;
        double ms = 0;
        bool ok = false;
        LlmStats llm;
        std::shared_ptr<const Info> info;
        std::shared_ptr<const Painter> art;
        std::shared_ptr<const TapeView> tape;
        std::shared_ptr<const RecallView> recall;
        std::shared_ptr<const PlanView> plan;
        clock::time_point at{};
    };
    enum class Phase { Idle, Recalling, Thinking, Reasoning, Writing, Tools };

    // ---- feed side: any thread ----
    // The palette. Constant after boot unless set_theme() replaces it on the owning render
    // thread; every paint reads it live, so a cache miss re-renders in the new colours.
    Theme th_;
    // The languages this screen's fences may name. Empty until boot loads them, which is why the
    // status row says so out loud rather than painting an untagged fence as some language.
    GrammarSet grammars_;

    // A lifecycle event, in a fixed slot. kEventSlots is sized for a turn's worth of tool
    // cards and notes with room to spare; a full ring refuses and counts.
    static constexpr size_t kEventSlots = 256;
    SlotRing<kEventSlots, Event> q_;
    std::atomic<uint64_t> next_token_{1};   // the tool cards' tokens; a fetch_add, no counter lock

    // The feed order, stamped once per hand-off whether it is an event or a run of streamed bytes.
    // Two channels would otherwise lose the causal order between them — the answer's first byte
    // has to land after the last reasoning byte and before llm_end, and only a shared counter can
    // say which came first. A fetch_add; no lock, no queue.
    std::atomic<uint64_t> order_{1};

    // A streamed card's text: one fixed-capacity byte buffer per stream, filled by the thread
    // that streams it. The buffer has exactly one writer — the streaming thread — so appending a
    // delta is a plain copy, no CAS, no node, no allocation. Two words are shared and each has
    // one writer: `len`, how many bytes have been written (release, so the bytes arrive with the
    // length), and `read`, how many the render thread has taken. A byte is written only where the
    // reader has already passed or where it cannot yet reach, so the writer never touches a byte
    // the reader is reading; a delta that would land between those is refused and counted.
    // Positions are absolute and monotonic across calls, so a card's text never restarts.
    struct LiveBuf {
        static constexpr size_t kCap = 512u << 10;  // fixed, and equal to the cap the live cards already had
        std::array<char, kCap> bytes{};             // the streaming thread writes, the render thread reads published bytes
        std::atomic<uint64_t> len{0};               // bytes written; release after the bytes land
        std::atomic<uint64_t> read{0};              // bytes the render thread has taken
        // Everything below is stamped by the writer and published by the store on `len`, so the
        // render thread sees a run's bytes, its feed order, its clock and its token count together.
        std::atomic<uint64_t> run_start{0};         // order_ stamp of this run's first byte
        std::atomic<uint64_t> run_end{0};           // order_ stamp of this run's last byte
        std::atomic<uint64_t> run_tokens{0};        // estimated tokens in this run; a card ADDS each run's
                                                    // count, so a run boundary never restarts the number
        std::atomic<uint64_t> first_ns{0};          // when this run's first byte landed, ns from the steady epoch
    };
    LiveBuf reason_, say_;
    std::atomic<uint64_t> dropped_live_{0};   // bytes a full stream buffer refused because the reader was behind

    // everything below: render thread only — the agent thread never touches any of it; what it
    // hands over arrives through q_ (a SlotRing) and is claimed here.
    std::deque<Entry> entries_;   // render thread: the scene's own log, drained by drain_inline
    struct Cache { int w = -1, tw = -1; unsigned ver = 0; int spin = -1, view = -1, verb = -1; Canvas block; std::vector<CopySpot> spots; };
    std::deque<Cache> cache_;    // render thread: one canvas per Entry, positionally paired with entries_
    size_t printed_ = 0;     // drain_inline cursor (index into entries_)
    Info info_;
    TapeView tape_;
    PlanView plan_;
    LlmStats last_{};
    std::deque<double> tps_hist_;   // render thread: the last 24 measured rates, oldest first
    long calls_total_ = 0;
    int turn_calls_ = 0, turns_ = 0, tools_turn_ = 0;
    long turn_out_ = 0;      // output tokens this turn: each call's completion_tokens added
    // The session's own totals, as the server counted them: what verbose calls "session".
    long in_total_ = 0, out_total_ = 0, cached_total_ = 0;
    Phase phase_ = Phase::Idle;
    bool busy_ = false;
    std::string running_tool_;
    Entry* live_reason_ = nullptr;   // this call's streaming cards (newest entries)
    Entry* live_say_ = nullptr;
    clock::time_point turn_t0_{}, phase_t0_{}, reason_t0_{};
    double last_turn_ms_ = 0;

    std::u32string input_;
    size_t cursor_ = 0;
    std::string hint_;
    int scroll_ = 0, tick_ = 0;
    mutable int tools_scroll_ = 0;                       // calls scrolled past, newest first; clamped as it paints
    mutable struct { int x = 0, y = 0, w = 0, h = 0; } tools_box_;   // where the box last landed
    struct CopyHit { int x, y; size_t idx; int spot; };   // spot: a code block's badge in cache_[idx], -1 = the card's
    mutable std::vector<CopyHit> copy_hits_;             // the badges of the last painted transcript
    mutable int flash_idx_ = -1, flash_spot_ = -1, flash_until_ = 0;   // the badge just clicked shows a check until tick_ passes this
    ReasonView view_ = ReasonView::Tail;
    Verbosity verb_ = Verbosity::Normal;
    std::unique_ptr<Frame> frame_;
    std::string last_tail_;

    Tab tab_ = Tab::Chat;
    struct TabHit { int x0, x1; Tab t; };
    std::vector<TabHit> tab_hits_;
    int tab_end_ = 0;   // the column the tab bar's last tab ends on
    std::vector<AgentLane> agents_;
    EngineView engine_;
    int agents_scroll_ = 0, agents_view_ = 0;   // view: 0 tiles, 1 list
    long focus_serial_ = 0;                     // the tile shown alone; 0 = the wall
    struct LaneHit { int x, y, w, h; long serial; };
    std::vector<LaneHit> lane_hits_;
    int opt_sel_ = 0;
    mutable int opt_y0_ = -1, opt_n_ = 0;   // where the settings rows last landed
    bool sidebar_off_ = false;
    int note_epoch_ = 0;
    clock::time_point note_at_{};

    void post(Event e);
    void stream(LiveBuf& b, const std::string& delta);   // the streaming thread's side
    // The render thread's side: flush whole runs, oldest feed-order first, never past `stamp`.
    void flush_before(uint64_t stamp);
    void flush_run(LiveBuf& b, Kind kind, Entry*& live);
    void apply();
    void apply(Event& e);
    Entry& push(Kind k, const std::string& text);
    void close_live(clock::time_point at, double latency_ms);
    bool stale(size_t i, int w) const;
    const Canvas& block(size_t i, int w);
    Canvas render(const Entry& e, int w, std::vector<CopySpot>* spots = nullptr) const;
    double work_ms() const;
    void paint_transcript(Frame& f, int x, int y, int w, int h);
    void paint_splash(Frame& f, int x, int y, int w, int h) const;
    void paint_sidebar(Frame& f, int x, int y, int w, int h) const;
    void paint_plan(Frame& f, int x, int y, int w, int shown) const;
    void paint_tabbar(Frame& f, int x, int y, int w);
    void paint_epoch_note(Frame& f, int x, int y, int w);
    void paint_chat(Frame& f, int x, int y, int w, int h);
    void paint_cpp(Frame& f, int x, int y, int w, int h) const;
    void paint_agents(Frame& f, int x, int y, int w, int h);
    void paint_options(Frame& f, int x, int y, int w, int h) const;
    void paint_sessions(Frame& f, int x, int y, int w, int h);
    void paint_prompt(Frame& f, int x, int y, int w, int& cur_x) const;
    void paint_status(Frame& f, int y, int w) const;

public:
    // ---- Sessions History & Step-by-Step Replay tab (render thread) ----
    enum class HistoryFilter : uint8_t { All, Turns, Tools, Errors };

    void set_history(std::shared_ptr<const core::HistoryIndex> idx);
    bool history_in_session() const { return hist_open_; }
    void history_move(int d);
    void history_enter();
    bool history_back();
    void history_turn_step(int d);
    void history_cycle_filter();
    void history_toggle_raw() { hist_raw_ = !hist_raw_; }
    bool history_raw() const { return hist_raw_; }
    HistoryFilter history_filter() const { return hist_filter_; }
    bool history_open_session(const std::string& sid);
    std::string history_selected_session_id() const;
    std::string history_copy_text() const;

private:
    std::vector<size_t> history_filtered_steps(const core::SessionHistory& sh) const;
    std::shared_ptr<const core::HistoryIndex> hist_;
    bool hist_open_ = false;
    bool hist_raw_ = false;
    HistoryFilter hist_filter_ = HistoryFilter::All;
    int hist_sess_sel_ = 0, hist_sess_scroll_ = 0;
    int hist_step_sel_ = 0, hist_step_scroll_ = 0;
    struct HistHit { int y; int index; bool is_back; };
    std::vector<HistHit> hist_hits_;
};

}  // namespace ui
}  // namespace dd
