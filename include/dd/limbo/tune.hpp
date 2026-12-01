#pragma once
// dd/limbo/tune.hpp — `ariadne limbo tune`: size stack.conf for THIS card by measuring it.
//
// stack.conf ships "the numbers measured on the 16 GB card this was developed against". On any
// other card they are wrong, and silently: a context that does not fit is an OOM at load, an AFE
// model that does not fit refuses to start. tune starts the server with candidate settings,
// measures what it serves with and the VRAM it takes, and writes the winner.
//
//   main   the largest MAIN_CTX that loads and fits (a ladder from the configured value down
//          by halves to 16384), then, with a draft model configured, the fastest
//          MAIN_DRAFT_N_MAX at that context. A context of 32768 or less gets no KV staging
//          pool (an empty MAIN_KV_POOL), as stack.conf documents.
//   afe    the fewest AFE_N_CPU_MOE (MoE expert layers kept on the CPU) that loads and fits:
//          the more of the model on the card, the faster it decodes. AFE_VRAM_BLOCK_MIB follows
//          from what it measured: the VRAM others may hold and the AFE model still start.
//
// "Fits" is the server's own VRAM plus what was in use before it started plus a reserve (the
// desktop, mazemaker's embedder) within the card. It never runs beside a serving stack (never two
// models), stops every server it started, keeps stack.conf.bak-<time> before it writes, and with
// --dry-run writes nothing. The measured rows go to <home>/bench/tune-<target>-<time>.json.
//
// It replaces the external llama-specbench sweep and mazemaker's stack-size.py, which turned a
// specbench results.json into these keys.

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "dd/limbo/stack.hpp"

namespace dd {
namespace limbo {
namespace tune {

using Keys = std::map<std::string, std::string>;

struct Row {
    Keys keys;                              // what this candidate set
    bool ok = false;                        // it loaded and answered
    std::string err;
    std::optional<double> decode_tps, ttft_s, accept_pct;
    std::optional<long> vram_used_mib;      // the server's own: in use while it served, minus before
};

struct Budget {
    long card_mib = -1;      // total VRAM; -1 = unknown (no nvidia-smi): a row that ran fits
    long others_mib = 0;     // in use before tune started anything
    long reserve_mib = 1024; // left free
};

// ---- testable pieces -------------------------------------------------------------------
// From `top` down by halves (rounded down to 1024), `top` first; `floor` is always the last.
std::vector<long> ctx_ladder(long top, long floor = 16384);
// Ran, and the server's VRAM + what was in use before + the reserve is within the card.
bool fits(const Row& r, const Budget& b);
// main: among the rows that ran and fit, the largest MAIN_CTX, and at it the fastest decode.
std::optional<size_t> choose_main(const std::vector<Row>& rows, const Budget& b, std::string& why);
// afe: among the rows that ran and fit, the fewest AFE_N_CPU_MOE.
std::optional<size_t> choose_afe(const std::vector<Row>& rows, const Budget& b, std::string& why);
Keys derive_main(const Row& winner);
Keys derive_afe(const Row& winner, const Budget& b);
// stack.conf with each key's KEY= line replaced where it stands (order, comments and every other
// key kept), a key without a line appended at the end. `changed`: whether the text moved.
std::string apply(const std::string& text, const Keys& keys, bool& changed);

// One candidate measured. The command's runner starts the real server; tests inject their own.
using Runner = std::function<Row(const Keys&)>;
// main: the ladder until one context runs and fits, then the other draft values at that context
// (only with a draft model): the context's own row already ran the configured `current_n_max`.
// Every row measured, in order.
std::vector<Row> search_main(const Runner& run, const std::vector<long>& ctxs, const std::vector<long>& n_maxes,
                             const Budget& b, bool has_draft, long current_n_max);
// afe: the fewest AFE_N_CPU_MOE in [0, max] (even values) that runs and fits. More layers on the
// CPU never takes more VRAM, so it is a binary search: `max` first (nothing fits when it does
// not), then halving the gap — about six loads, where a ladder would be up to seventeen.
std::vector<Row> search_afe(const Runner& run, long max, const Budget& b);

struct Options {
    std::string target = "main";   // main | afe
    std::string profile;           // main only; default MAIN_PROFILE (dense is the one tune sizes)
    std::vector<long> ctx;         // main: the contexts to try instead of the ladder
    long reserve_mib = 1024;
    bool dry_run = false;
};

int cmd_tune(const Stack& s, const Options& o);

}  // namespace tune
}  // namespace limbo
}  // namespace dd
