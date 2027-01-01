# PLAN — continuous build to the end

Scope rule: this plan contains **only gaps an engineer can close without an
operator decision**. Anything that changes what the harness is allowed to do,
spends money, or picks a backend is listed under **Not in this plan** with the
reason. Ordering is by (1) correctness of what already ships, (2) measured cost,
(3) blast radius.

Build protocol, every wave, no exceptions:

1. read the seam (`read_file`, not from this document — line numbers drift)
2. change it
3. `make test` — green means the suite ran, not that it compiled
4. **run the thing that changed and look at its output**
5. record the number in `docs/PARITY.md` and the claim in `README.md`
6. commit. One wave = one commit. A wave is done at the commit, not at the build.

Anything in this file that a run contradicts gets deleted from this file, not
special-cased.

---

## W1 — the tool-result envelope (highest cost, one seam)

**Closed.** The caps are config-driven and a cut names itself. `tool_output`
ships in `src/core/default_config.cpp` and `examples/ariadne/config.yaml`;
`tools::resolve_tool_output_from(cfg)` resolves it against the config the
process loaded, and both mains hand the result to `ShellOptions::max_output`
and `FsLimits` (`max_lines`, `max_line_length`, `max_read_bytes`) instead of
header constants. `run_terminal` reports `bytes_dropped` with the marker
`[truncated: N of M bytes dropped]`; `read_file` reports `lines_dropped`,
`lines_cut` and `next_offset`, and counts lines before `offset` as asked-for,
not lost. `terminal_hints::annotate_failure` rides a non-zero exit, with the
two rules the port lacks.

| step | change | proof |
|---|---|---|
| 1a | `tool_output: {max_bytes, max_lines, max_line_length}` in config; `tools::get_tool_output_limits()` resolves it (defaults 50000 / 2000 / 2000, never raises). `ShellOptions::max_output` and `fs_read`'s `limit` read from it instead of header constants. | a config with `max_lines: 3` yields exactly 3 lines and a `next_offset`; the same binary with the section absent yields the defaults |
| 1b | `fs_read` applies `max_line_length`; a cut line is marked `line_cut` with the byte count it dropped | a fixture with one 40 KB line returns a bounded string, and the marker says how much went |
| 1c | truncation becomes resumable: both `run_terminal` and `read_file` report `bytes_dropped` / `lines_dropped` plus the resume offset (`fs_tools` already computes `next_offset`; `shell.cpp:1343` already reports `output_bytes`) | a `grep -R` over the tree returns bounded output whose reply names the offset that continues it |
| 1d | `terminal_hints::annotate_failure(cmd, exit, output)` on non-zero exit, plus two rules the port lacks: **empty output with exit 0**, and **output truncated, N dropped — narrow the command**. The port has 4 rules (`gh` JSON field, `command not found`, `ModuleNotFoundError`, import) and neither of these is among them | the two classes that cost real work this session: `cp -r` producing a 0-byte "before" with exit 0, and a hunk that appended at EOF. Each must now come back with a hint naming the cause |

Exit criterion (number, not prose): one binary, one prompt, `DD_TAPE_LOG`, config
differs only by `tool_output`. **Achieved** — two homes, config differing by the
single `max_bytes` line (8000 vs 2000000), `grep -R TODO` over 1200 files
producing 1,009,800 bytes:

| call | bounded | unbounded | delta |
|---|---|---|---|
| 1, no result yet | 4315 | 4315 | 0 |
| 2, carries the result | 9207 | 22151 | +12944 |
| 3, result still in tape | 9403 | 22308 | +12905 |

`level` stayed `ok` in both arms: the bound buys window cost, not a compaction.
Two premises in this wave were falsified on the way and fixed at the source
rather than worked around: `get_tool_output_limits()` re-reads the home
`config.yaml`, so a `--config` override was ignored, and its defaults (50000 /
2000 / 2000) would have widened an unset config sixfold; and hint detection
matches English wording while `/bin/sh` is bash under a German locale, so
`annotate_failure` never fired — the child is pinned to `LC_MESSAGES=C`.
Turn count was not a lever here: both arms finished in 3 calls, 2 tools.

## W2 — verbose tells the truth about a result

**Closed.** `preview()` became `result_facts()`: the reply's own accounting
(`output_bytes`/`bytes_dropped` on a shell reply, `total_lines`/`lines`/
`lines_dropped`/`lines_cut`/`next_offset` on a read) drives the card. The header
status carries the loss at every verbosity, verbose adds the reconciliation row
and the resume offset, and the card's own row cap is announced (`wrap_rows`
returns the rows its cap did not show). Two premises died in the run: the
header's fixed name budget (`w - 26`) clipped a long status onto the name, so a
tight header showed `✓ done · …` — the datum now degrades through a fit ladder
and, when nothing fits, moves to the wrapped accounting rows; and the account
was one clipped row, which reads as a finished sentence, so it wraps instead.

| step | change | proof |
|---|---|---|
| 2a | `ResultFacts` from the reply; header status carries the dropped count | `row_text` finds `✓ done · 1,001,800 bytes dropped` on a truncated result, at 150 cols |
| 2b | verbose reconciliation row + resume offset; the card's own cap names its hidden rows | `8,000 of 1,009,800 bytes reached the model · 1,001,800 dropped`, `300 of 1,312 lines · 1,012 dropped · continue at offset 301`, `… +N rows past the verbose cap` |
| 2c | narrow-width degradation, not clipping | at 44 cols inline the header stays `✓ done ┐` and the account wraps to `model · 1,001,800 dropped` |

Live: `DD_VERBOSE=verbose build/ariadne --home /tmp/dd_ab/a -- "grep -R TODO
/tmp/dd_ab/src"` printed both rows on the real card. Card height at normal
verbosity grows by one row (16 → 17) because the cut row is real.

## W3 — fold duplicated inline logic into the ported modules (no new behavior)

W5's two premises were falsified by the tree on 2026-10-28 and are deleted here,
not worked around:

- ~~`binary_extensions::has_binary_extension` vs the inline detection at
  `fs_tools.cpp:130`~~ — the inline check is not an extension check. It is a
  content probe: `std::memchr(buf.data(), 0, min(r, kBinaryProbe))` with
  `kBinaryProbe = 8192` (`src/tools/fs_tools.cpp:29,130,319`). The module is a
  lowercase-extension-set lookup with **zero call sites** in `src/` or
  `include/`. Making it the source of truth would *change behavior* — it refuses
  a text file named `.dat`/`.db`/`.idx` and accepts a binary with no NUL inside
  the probe window — so it is not a refactor. The only honest shape left is an
  extension **pre-filter** that skips the open+read, with the NUL probe staying
  authoritative and the reply byte-identical; that is a cost change, not a fold,
  so it belongs in its own wave with its own measurement.
- ~~`patch_apply`'s binary refusal, exercised only by a test~~ — there is no
  binary check in `src/tools/patch_apply.cpp` at all. The refusal lives in
  `fs_tools.cpp:324`, the edit path.

**Still in scope, and it is a real fold:** `tools::interrupt` vs the inline cancel
path — `src/dd_tui.cpp:207-216` (`g_sig`, `on_term`, `install_term_handlers`) and the
skipped call's own result, synthesised at `src/agent/agent.cpp:124-126`. Constraint
found by reading, not assumed: the module holds the flag that is *current*
(`bind`/`current`/`signal`/`clear`/`is_interrupted`, `include/dd/tools/interrupt.hpp:19-27`),
while the live path hands the running command a **per-call** `std::atomic<bool>*`. The
fold must keep the per-call flag, or Esc stops one command and cancels the next one too.
**Landed 2026-11-01; reshaped since, and the constraint held.** The cancel hand-off is one module,
`dd::tools::interrupt` (`include/dd/tools/interrupt.hpp:19-27`): an atomic pointer to the flag the
running call watches — `bind`, `current`, `signal`, `clear`, `is_interrupted` — because a global bool
would fire a turn that has not started yet. The flag itself is `Agent::interrupt_requested`, bound once
beside the agent (`src/dd_tui.cpp:1458`); a signal reaches it from the handler at
`src/dd_tui.cpp:207-216`, the UI's own `interrupt()` override does the same (`src/dd_tui.cpp:1438`), a
turn starts from `interrupt::clear()` (`src/dd_tui.cpp:1438`), and every call in flight hands the module's
pointer to the shell as `opt.cancel` (`src/dd_tui.cpp:1438`, `src/dd_tui.cpp:262`). What the fold made
visible: a plain signal had been setting a flag nothing read. The per-call pointer is still what the
running command holds, which was the constraint.

Invariant that must survive the move: **every tool call the loop skipped gets a
result message**. That is what keeps the tape legal. Proof: existing tests stay
green plus a UI test asserting a cancelled batch has a result for every call id.
Behavior must be byte-identical before and after — this wave is a refactor, and
if the reply JSON changes it is not a refactor.

Measured, not assumed: `tests/tools_interrupt_test.cpp` is now 23 checks, and the batch invariant is
proven as *bytes* rather than as a count — the interrupted `run_terminal` returns its cancelled
envelope and the skipped sibling returns the envelope the dispatcher synthesises, and the two dumps
are asserted equal apart from the `id` field that legitimately differs. `tests/interrupt_live_probe.py`
drives the real binary on a real pty against a stub that issues a batch of two shell calls and sleeps
6 s: Esc (byte `0x1b`) lands mid-call, the stream ends `interrupted`, and the second call's result
comes back carrying `"cancelled"` and `"interrupted"` — a repaint cannot fake a message the run never
produced. Both green. Full suite after the fold: **109 test binaries, 0 failed** (`make -j4 test`,
2026-11-01), the same count as before the change.

## W4 — transient retry on the wire (reliability)

**Closed, and reopened for the one class it filed wrong (2026-11-04).** One rule, in one place:
`wire_failure(WireResult)` (`include/dd/agent/retry.hpp`) answers `None / Answer / Cancelled /
Transient`, and only `Transient` is sent again. A state the server is in can change on a second
send; a verdict on the request cannot. The rule is therefore a list, not a range: `retryable_status`
(408, 429, 500, 502, 503, 504) is `Transient` while nothing has been handed out, and every other
4xx — 400, 401, 501, 505 — is the answer. A 429 was the name the first version filed under "a 4xx,
so final"; it is the request not served *yet*, and the server says when to ask again. So the wait
is `wire_wait_ms`: the longer of `wire_backoff_ms` (250 ms base, 2 s cap — `jittered_backoff` scaled
to the wire) and the server's own `Retry-After`, refused when it would run past the call's
`retry_budget_ms` (150 s, the ladder's own sum), because a client that sleeps toward a failure it already knows is
spending the operator's turn. `HttpLLM::chat` (`src/agent/http_llm.cpp`) holds the send loop and
`prime` takes the same rule through `net::Response`; `DD_WIRE_ATTEMPTS` and `DD_WIRE_BUDGET_MS` are
the levers. Both binaries run that one transport now: `ariadne-agent` used to carry a second,
single-shot curl call with no policy at all.

| rule | where | proof |
|---|---|---|
| a state that can differ is re-sent: refused connect, a socket cut before the response line, a 408/429/500/502/503/504 that handed nothing out | `wire_failure` + `retryable_status` | `build/dd_wire_retry_tests` — a fake loopback endpoint answers 500 then 200: exactly two connections, ≥245 ms between them, the answer lands |
| a stream that already spoke is never re-sent | `StreamSink::spoke` | same suite: a delta handed out, then the socket cut — one connection, the caller keeps the words it got, nothing is spoken twice |
| a verdict on the request (400, 401, 501, 505), the byte cap and the stall clock are answers, not hiccups -- and so is an error chunk the stream sent *after* a delta reached the caller | `wire_failure` + `retryable_status` | one connection, no pause paid (<200 ms), the server's own words come back; an error chunk after a spoken delta is `Answer` |
| a provider that failed *before its first token* is a state, not a verdict: OpenRouter delivers it as an error chunk inside a 200 (`Upstream error from <provider>: The response stream was interrupted ... Please retry the request.`) or as a 200 whose body is not a stream at all | `wire_failure` (`stream_error && !spoken`) + `bodiless` in `HttpLLM::chat` | same suite: a 200 carrying that chunk, then the answer -- exactly two connections and the answer lands; a bodiless 200 naming the upstream is asked once more and its own words come back instead of an empty assistant message |
| a rate limit is waited out for as long as the server asked | `wire_wait_ms` + `retry_after_seconds` (`src/net/http.cpp`) | same suite: 429 with `Retry-After: 1` then 200 — exactly two connections, ≥990 ms apart, the answer lands |
| a rate limit climbs a seconds ladder, not the millisecond socket backoff: 250 ms, 500 ms, 1 s, then 1 s, 5 s, 15 s, 30 s, 1 min | `wire_rate_wait_ms` | same suite: every rung asserted with its jitter band, plus a live run — three 429s then 200 is four connections and 1,878 ms, and the answer lands |
| a wait longer than the budget is refused, and the failure says so | `budget_spent` + `retry_budget_ms` | same suite: 429 with `Retry-After: 120` against a 400 ms budget — one connection, no sleep, the error names both the 120 s and the budget |
| a call cut by Esc is never re-sent | `cancelled` in `WireResult` | one connection at most, no backoff paid, the error says `interrupted` |
| the send count rides out, so a slow endpoint is visible | `CallStats.attempts` → `LlmStats.attempts`; `with_sends()` on the error | the suite asserts `attempts == 2` and that `latency_ms` counts the whole wait, not only the send that answered; the engine row renders it as `· ×2` and the verbose status row as `sent 2` (`dd_ui_tests`) |
| `DD_WIRE_ATTEMPTS=1` is the old one-shot wire | `HttpLLM::retry_attempts` | the suite: one connection, and the error names the server's reason without a send count |
| what a call *did* rides out beside how many sends it took: the status that answered, the status that started a re-send, the wall clock the pauses cost, the server's own `Retry-After`, and the response headers an operator can act on | `CallStats.status/first_status/waited_ms/last_wait_ms/retry_after_s/headers` → `LlmStats` → `wire_line` (`src/ui.cpp`) | same suite, live: three 429s then a 200 answer reports `status 200`, `first_status 429`, a waited time inside its own latency, `last_wait_ms` at the 1 s rung, and `x-ratelimit-remaining-requests: 199` in the headers with `content-type` absent; `dd_ui_tests` asserts the line itself and the panel rows that carry it |

### W4b — `/verbose verbose` is the instrument, not a bigger card

The double level is where a run is read rather than watched. At `Verbose`:

- **every call leaves a line** (`Kind::Wire`): `http 200 (first 429) · 3 sends · 1.9s waited (last 1s),
  server asked 1s · in 4,123 (960 cached, 23%) · out 300 · 61.2 t/s · prefill 410.0 t/s · session 41.0k in /
  3.2k out · epoch 7 · tape 24/24 msgs · 21.0k tok · marks 64.0k/128.0k/96.0k · ledger rev 12 anchor ·
  rebases 2 (turn start → epoch 7)`, and a second line with the response headers that are not transport
  plumbing. The entry is pushed on the render thread, so `/verbose` decides whether the transcript holds
  it at all — a normal run is byte-for-byte what it was.
- **the status row** adds `in`, `cache N (M%)`, `sent N · <waited>`, `http <status>`, `rev N anchor|delta`
  and `rebases N` to the accounting it already carried.
- **the engine panel** adds `in`, `sends`, `http`, `hdrs`; **the tape panel** adds `marks`
  (high watermark / fast layer), `rebase` (count and the last decision, skipped ones included) and
  `ledger` (the revision, and whether the newest revision on the tape is the list itself). Both are paid
  for in height and keep their shorter form on a terminal that cannot hold them — more must never cost a
  panel that showed less.

## W5 — redact untrusted server text at the point it enters the prompt

**Closed** by `a42b913` (ancestor of HEAD). One rule: a server's prose is masked
where it enters the prompt, its schema is not touched. `src/dd_tui.cpp:1012-1012`
masks the tool `description` through
`dd::agent::mask_secret_tokens(desc->str, SecretPolicy::ServerProse)`;
`src/dd_tui.cpp:1012` masks the server's `instructions` the same way. The
`inputSchema` node is deep-copied untouched (`:1105`), so names, enums and
`required` stay byte-identical — a masked schema would make the model call things
the server never offered. `SecretPolicy::ServerProse` deliberately drops the
slash rule (`include/dd/agent/redact.hpp:52`): a path is prose, not a credential,
so `src/tools/shell.cpp` would have been starred. Tool output keeps the old
policy through `mask_secrets` → `src/context/render.cpp:31`, which calls the
module rather than copying it.
```
## W6 — MCP schema cache at boot (the IO half, now ported)

**Closed.** One rule, one file: a cached manifest may be served only while the config
still hashes to what was cached. `dd/tools/mcp_schema_cache.cpp` now holds the whole
half — `cache_path`, `load_all`, `save_all`, `get_cached_entry`, `has_cached_entry`,
`write_cache_entry`, `clear_cache_entry`, plus `server_fingerprint`, which folds ariadne's
per-name `tools: {name: {enabled}}` gate into the payload Python spells as an exclude
list, so disabling a tool changes the key. `config_fingerprint` is unchanged and keeps
its Python ground-truth cases.

The file is one object read and rewritten whole, so a write is a read-modify-write: a
kernel `FileLock` on a sidecar (`include/dd/core/fslock.hpp`) makes two threads *and two
processes* writing two servers not lose one of them — a userspace mutex could not cover
the second dd on the same home, which is why W10d deleted the mutex this paragraph once
described. It is a boot and operator-command lock, not a hot one. Writes go through a temp file in the same
directory + `fsync` + `rename`, mode 0600, then a directory `fsync` — a rename that is
not durable would silently cost the next boot a live list it already paid for.

What the cache saves is the `tools/list` round trips, **not** the connect: boot still
handshakes, so an unreachable server still shows as unreachable rather than as a stale
tool list. Headers are not part of the key, as in Python — they do not change the
manifest. Priority was low for the same reason it is now closed cheaply: `list_tools()`
runs at boot and on a bare `/server`, **not per turn**, so this is boot latency, not
token cost.

| rule | where | proof |
|---|---|---|
| an entry is served only on a matching fingerprint | `get_cached_entry` | `build/dd_mcp_schema_cache_tests`: match served, changed key missed, absent server missed; a served entry is a copy, so mutating it cannot poison the file |
| ariadne's `tools: {name: {enabled}}` gate is part of the key | `server_fingerprint` | same suite: `enabled: true` equals absent, disabling a tool changes the key, moving the url changes it, rotating a header does not |
| the write is atomic and 0600 | `save_all` | same suite: byte-equal round trip, mode 0600, no `.dd-tmp-*` left behind, parent dir created on a fresh home |
| an unchanged manifest is not rewritten | `write_cache_entry` | same suite asserts the mtime is identical; the boot test asserts the served boot leaves the file byte-identical |
| a corrupt or partial cache costs a live list, not a boot failure | `load_all` | same suite: empty, garbage, a truncated document, a list and a scalar all read as empty |
| two writers do not lose a server | the kernel lock | same suite: 8 threads write 8 servers, all 8 present and all keyed |
| boot reads disk on a match and lists live on a miss | `src/dd_tui.cpp` boot loop | `build/dd_mcp_cache_boot_tests`: a server whose `tools/list` costs 400 ms — boot 1 asks and writes, boot 2 asks nothing but handshakes and is served, a url edit asks again and re-keys, the moved config is served on its next boot |
| a cached manifest registers the same tools, masked the same way | the same registration path | boot test asserts the chat body carries the cached name, enum and `required` byte-identical, the raw key absent, the masked form present, and `schema cached`/`(cache)` in the readouts |

## W7 — mid-turn steering

**Closed.** Steering is a seam, not a widget. `Agent::steer_hook` (`src/agent/agent.cpp:469-473`)
runs at the round boundary — after the tool results are appended, before the next request,
never while a tool call is executing — and what it returns rides as user messages, which
`TapeEngine::on_steering` (`src/context/engine.cpp:943`) stamps `steered` so the fold is a fact
of the tape. The count is the turn's (`begin_turn` resets it at `:406`). `/interrupt` keeps its
meaning and stays the only mid-call action.

| step | change | proof |
|---|---|---|
| 7a | the hook at the boundary; folded text joins as a user turn | `test_steering` (`tests/agent_loop_test.cpp:419`): two prompts typed mid-turn reach the engine at the boundary, the model sees both, neither twice |
| 7b | the hand-off behind it: `818e37c` landed the seam, `7b570ab` replaced the mutex + `std::deque` with `dd::core::SlotRing<16`, drained by one `claim_all` per boundary, overflow held by the key handler alone | a prompt typed while an answer streams prints `◈ steered · 1 prompt entered this turn` in a tmux pane, and the answer carries it |

## W8 — calibration from measurement, not guesses

**Closed.** `ariadne-skills replay` now measures the offer rule against the catalogue a home actually
holds, and the thresholds it shipped are the numbers the measurement produced. Ground truth is
behavioural: the corpus is 1333 real operator asks harvested from Daedalus's own session log,
each labelled with the skill ids the harness *actually opened* after that ask — 169 opened a
skill, 1164 opened none. The shipped rule offered 296 times over those 1333 asks, 228 of them
on asks that opened nothing at all, and was right at rank 1 only 23 of 70 times it was judged
(prec 0.34). The fitted rule offers 217, false 171, prec 0.41.

| step | change | proof |
|---|---|---|
| the corpus is harvested, not written | `bench/replay_corpus.py` | injected harness text dropped by marker not by length (1312 injected, 496 short of 4275 user turns), asks deduplicated, labels read out of the assistant's own `skill_view` calls and filtered to ids the live catalogue holds — 502 of 502 entry lines parsed, so no stale name becomes a phantom "right" |
| replay measures the rule's own levers, not just a score sweep | `cmd_replay` (`src/cli_main.cpp`) | `--home DIR` opens the real catalogue (502 skills); the run prints score sweep, matched × mass grid, precision at rank 1, false offers over the unlabeled half, and the open-bar sweep |
| the term-count lever is not the lever | the grid | `min_matched` 1→4 at every mass keeps precision between .32 and .44; `matched>=4` is strictly worse (104 offers, 8 right, prec .32, top-3 recall 28 → 10). So `min_matched` stays 2 |
| the absolute evidence bar is | the grid | mass 6.4 → prec .34, 7.12 → .37, **9.5 → .41**, 11.9 → .36 at the same recall. `offer_mass` 6.5 → 9.5, `calibrated_at` 568 → 502 (measured, not guessed) |
| opening a head costs the model a head | the open-bar sweep | at 0.25 the rule opens 73 heads for 9 right ones; at 0.40 it opens 17 for 4. `open_score` 0.25 → 0.40 |
| the numbers reach the running harness | `Router::offers` passes `cat->size()` | `examples/ariadne/config.yaml` carries the same three numbers and the generated `default_config.cpp` shows them; `build/dd_know_router_tests` re-derives `needed()` from the defaults (9.5 at 502, 4.65 at 20, 12.6 at 3700, never under 1) |
| the curve is reported, not asserted | `docs/PARITY.md` "Calibration" | the two-row before/after table, the lever finding, and what the numbers are *not*: precision is a floor because labels are what the model did rather than what it should have done, and the corpus cannot measure the `find()` call a good offer saves |

`make test`: 0 test binaries failed.

## W9 — keep the docs honest as each wave lands

**Closed.** Re-derivation is a tool, not a habit: `make doc-audit` (`bench/doc_audit.py`)
expands the three product recipes from the `Makefile`, walks the transitive `#include`
closure from them, and checks every path-and-line citation in `README.md`, `docs/*.md`
and — since the 2026-11-04 audit — plan.md, ARIADNE-GATEWAY-PLAN.md and BLOG.md
against the tree. It fails on a claim the tree contradicts, so a wave that
moves code cannot leave a doc pointing somewhere else.

| what | where | proof |
|---|---|---|
| reachability is derived from the recipes, not remembered | `bench/doc_audit.py` | `ariadne` 100 TUs, `ariadne-agent` 29, `ariadne-skills` 59; closure reaches **216 files** (101 TUs, 115 headers); **33 of 134** `src/*.cpp` linked into no product binary, **47 of 162** headers reached by none, 16 of 35 header-only ports unreached |
| the README defers the unwired list to the tool | `README.md:500-502` | rebased 2026-10-29: `README.md` points at `make doc-audit`, which prints the measured list and rejects any name the README claims that the closure reaches. Measured today: **33 of 134** `src/*.cpp` linked into no product binary, **47 of 162** headers unreached, 16 of 35 header-only ports unreached |
| a citation must point at the thing it describes | `citations()` | every backticked path-and-line is resolved and compared with the paragraph that cites it; an anchor whose lines share no token with the paragraph is `ANCHOR DRIFT`. Python provenance is written `py:` (10 rows in `docs/KNOWLEDGE.md`) so it is never mistaken for a repo path; runtime artifacts beside the binary (`config.yaml`, `brief.md`, `report.md`, `SKILL.md`) are excluded |
| anchors that waves moved | `docs/PARITY.md` | rules 807-815 → 934-944; prompt voice 783-797 → 908-925; contract wiring 824-833 → 911-917; plan ledger 490, 716-742, 928-944, 1220-1249 → 527, 790-810, 1019-1032, 1177, 1338-1344; steering 1159 → 1195; the README's steering line 95 → 107; `tests/ui_test.cpp:170-173`; thresholds cite the checked-in `examples/ariadne/config.yaml:85-87`, not the generated `default_config.cpp` |
| findings the waves falsified are marked, not left standing | `docs/KNOWLEDGE.md` F1, F4, F8, F10 | F1: retrieval fires at the turn boundary, on a rebase, and now on a steering fold (`src/context/engine.cpp:496`, `src/context/engine.cpp:599`, `src/context/engine.cpp:964`); F4: catalogues are refreshed (`src/dd_tui.cpp:1200-1211`); F8: `build_skills` keys are read (`wiring.cpp:22-29`); F10: home is beside the binary (`home.cpp:95`, `dd_agent_main.cpp:145-150`) |

`make doc-audit`: clean — 187 citations, 0 unresolved or drifting, 0 wiring claims.

## W10 — no locks, no queues: every hand-off becomes atomic ownership

Last, deliberately: its blast radius is every cross-thread site in the tree, so a wave that
changes hand-off *shapes* has to land after the behaviour it carries is final. Inventory read
from the tree, not from `PARITY.md`. It changes no capability, spends nothing, picks no backend,
so it is engineer-decidable like every other wave:

| what | where | why it is in scope |
|---|---|---|
| 3 mutexes, 8 `lock_guard` sites | `src/agent/retry.cpp` (jitter counter), `src/agent/prompt_cache_boundary.cpp` (x3), `include/dd/gateway/pairing.hpp` + `src/gateway/pairing.cpp` (x4) | the only locks left anywhere, and 10d deleted them. Each was reached only by its own test binary (`tests/agent_retry_test.cpp`, `tests/agent_boundary_test.cpp`, `tests/gateway_pairing_test.cpp`) — single-threaded, so the lock guarded state no second thread reaches |
| 5 queues | `src/context/maze.cpp:278` (`Job`), `src/context/maze.cpp:278` (`LedgerEntry`), `include/dd/know/router.hpp:140` (`opened_q_`), `include/dd/learn/sink.hpp:43` (`q_`), `include/dd/ui.hpp:520` (`Scene q_`) | Vyukov MPSC allocates one node per push and grows without bound. `Scene::llm_content` (`src/ui.cpp:1058`) posted an event per streamed delta, so a long answer was thousands of nodes and thousands of string copies on the hot path. These five lines are where each hand-off lives today: all five are `SlotRing`s |
| 6 deques | `src/core/json.cpp:201`, `include/dd/know/working_set.hpp:10`, `include/dd/learn/episode.hpp:53`, `include/dd/ui.hpp:588`, `include/dd/ui.hpp:588`, `include/dd/ui.hpp:588` | not hand-offs — each has exactly one owning thread. They stay; each must name it |
| `core::park` / `unpark`, 12 sites | `src/know/catalogue.cpp`, `src/know/router.cpp`, `src/learn/sink.cpp`, `src/limbo/spawn.cpp` | a futex wait on an atomic word: no lock, nothing polls. Stays |
| `fsx::FileLock` x3 + `Ledger::FileLock` | `src/context/maze.cpp:290`, `src/context/maze.cpp:278`, `src/context/maze.cpp:332`, `src/learn/ledger.cpp:47` | cross-process durability on the spool and the ledger, held by the kernel, not by us. Out of scope |

The `where` column carries today's lines, not the ones the inventory found: where the wave landed, the
object named is the ring, the lock or the deque that replaced what was scoped.

**The shape.** `SlotRing<N>` gains a multi-producer side. One word per slot carries the stamp
*and* the state — `free`, `writing`, `published`, `taken` — so no thread reaches a state it did
not take. A producer stamps with one `fetch_add` on a shared counter, which makes publish order
global rather than per-thread, then CASes `free -> writing(seq)` on the slot it picked and writes
the payload only once it holds it. A consumer CASes `published(seq) -> taken` on the exact word it
read, and resets the slot after moving the payload out. Wait-free on both sides, fixed slots
reused, no node, no allocation in the steady state. The single-writer publish keeps its cheaper
path (`stamp == 0` means the sole writer owns the slot): the two shapes differ exactly where
ownership is taken, which is the whole difference between one producer and several.

| step | change | proof |
|---|---|---|
| 10a | multi-producer `publish`: shared stamp counter, `free -> writing(seq)` before the payload exists | `core_slot_ring_test` gains 8 producers against one consumer: nothing lost, nothing claimed twice, a drain in stamp order; clean under `make tsan` |
| 10b | `Scene` holds no queue: a streaming card's text lives in a fixed-capacity buffer its producing thread owns alone and only the **length** word is shared (bytes land before the length moves, release), so a delta costs no node and no copy; lifecycle events go through the ring | `MpscQueue` is gone from `ui.hpp`; the same answer streams in a tmux pane; an allocation counter in the test binary counts fewer allocations across a 200-delta turn than today, where every delta is a node plus a copy |
| 10c | `opened_q_`, `QueueSink::q_`, `Soaker::State::q` and `out` move to the ring; a refused publish is counted and named in the reply, never dropped — the maze spool stays the durable overflow | the refusal counter reads 0 on a live turn with tools firing; a deliberately full ring counts and the reply says so |
| 10d | the three mutexes go: the jitter counter becomes one `atomic<uint64_t>` (`fetch_add`); boundary and pairing are unwired, so their locks are **deleted** and their headers state the single owner instead of guarding state nobody else reaches | `src` and `include` contain no mutex, no `lock_guard`, no `condition_variable`; `make test` green |
| 10e | every remaining `std::deque` names its owning thread in the header comment | a fresh `grep -n "std::deque" include` shows an owner line above each one |
| 10f | `make tsan` grows past the ring to every site this wave touches | `make tsan` runs the ring, `Scene`, `QueueSink` and `Soaker` under ThreadSanitizer and reports no race |

**Landed** on `fix/audit-20261024`, each step built, run, and looked at. What the proofs read:

| step | the number the proof produced |
|---|---|
| 10a | 8 producers against one consumer: every payload claimed once **or** refused, per-producer order kept, stamps monotonic across the drain; clean under `make tsan` |
| 10b | `Scene` holds no queue. A counting allocator in `tests/ui_test.cpp`: **0 allocations** across a 200-delta streamed turn against **214** for the queue shape rebuilt in the same binary as the baseline, and **0** over 200 `SlotRing` publish/claim cycles |
| 10c | every refusal named: scene event ring **44 refused of 300** posted (`dropped_events()`), a stream buffer at its cap counts the bytes it refused (`dropped_live_bytes()`), router `opened_lost` **6 of 70** with each refused open still emitted to the sink, soak `unledgered` **44 of 300** with the 256 held slots still claimable through `take()`, learn `dropped()` asserted — and all three read **0** on a live turn with tools firing and a live drained soak |
| 10d | `src` and `include` carry no mutex, no `lock_guard`, no `condition_variable`: jitter is one `fetch_add`, the boundary registry is `thread_local`, pairing takes the kernel's file lock across its whole read-modify-write |
| 10e | every `std::deque` left in a header names the one thread that owns it |
| 10f | `make tsan` runs the ring, `Scene`, `QueueSink` and `Soaker`: no race reported |

No site needed the `SnapCell` fallback: the live-turn counters read 0, so every hand-off this wave touched is a ring, and the spool stayed the only durable overflow.

**Falsified, not asserted:** a ring is right only where the payload is owned by exactly one thread
on each side of the hand-off and the volume is bounded. If a live turn shows *any* refused publish
at a site, that site is not a ring: payload flow there becomes a `SnapCell` snapshot plus a park
word, and the refusal count goes in `PARITY.md` rather than being special-cased away. A streaming
delta is neither single-owner-per-side nor bounded, which is why 10b does not put it in a ring.
Done means the invariant is greppable: no lock, no queue, and every deque left says who owns it.

---

## Not in this plan

**Needs an operator decision** (capability, spend, or a security posture):

- ~~sub-agents~~ — decided and landed (see below): the operator opted in, so
  `delegate_task` runs children. The gate follows the child; the depth and the
  width are the code's, not the model's.
- a fetch/browser tool — until one exists there is no call site for
  `website_policy`, `threat_patterns`, `browser_camofox_state`, `tool_backend_helpers`
- `ssl_guard` — wiring it would bypass the CA verification all three HTTP clients rely on
- `env_passthrough` — which variables cross the shell boundary is a policy choice
- `budget_config`, `usage_pricing`, `state_scrub` spend/pricing — spend is the operator's
- `gateway` — a whole subsystem, not a module

- `delegation_output_schema`, `osv_package_parse` — no consumer in the shipping harness
- remote-backend levers (`prompt_caching`, `prompt_cache_boundary`, `payload_tape`,
  `classification`, `backend_kind`, `retry` beyond transient) — no lever against this
  llama.cpp server; cache reuse here comes from slot reuse (measured 0.68 → 0.78)

**Proven unnecessary against this backend** — falsified live, do not wire:

- `schema_sanitizer` + `unrename_tool_args`: `key-with-space`, `anyOf` nullable,
  `type:["string","null"]`, `$ref`, `enum` with `/`, `pattern` each returned **HTTP 200**
  from `127.0.0.1:8080/v1/chat/completions` with the schema passed unmodified. Wiring it
  would rewrite schemas for a problem the server does not have.
- `message_sanitization::close_interrupted_tool_sequence`: a transcript ending on a raw
  `tool` result with no assistant closer returned **HTTP 200**. The closer fixes nothing here.

**Landed after this plan closed** — kept here so the file and the tree agree:

- **cron job execution** (2026-11-21, operator decision) — `src/cron/` is no longer
  storage and schedule math alone: `src/cron/runner.cpp` runs the due jobs (the gateway's
  background ticker, `src/cron/executor.cpp` per job: a fresh ephemeral agent on a wire
  copy, the delegate child's assembly) and `ariadne --cron-tick` runs one pass by hand.
  The pipeline is the Python `py:cron/scheduler.py` tick: advance before run, pre-run script
  with path confinement, skills in the prompt, the output doc, `[SILENT]` suppression,
  delivery-target resolution (platform senders are still absent: a resolved target records
  `last_delivery_error` where the Python fell through to its standalone send), and
  `mark_job_run`. Due jobs park on the serve layer's shared turn claim instead of
  interleaving with a device turn. `tests/cron_runner_test.cpp` runs the pipeline against
  fakes and the script paths against a real interpreter; its TSan twin covers the worker/
  watchdog hand-off. `docs/PARITY.md` carries the shape and the divergences.
- sub-agents (`delegate_task`, `src/tools/delegate_tool.cpp`). One call spawns one
  focused child or up to three concurrently, each a fresh `agent::Agent` with its own
  transcript, todo ledger and the file/terminal toolset, one hop deeper than its parent,
  ended at depth 2. The parent's `ToolGate` vetoes a child's calls — a device paired
  without local tools cannot reach them through a child. PARITY.md carries the shape,
  the limits and the three divergences from the Python tool; `dd_delegate_tests` proves
  the caps, the prompt, the two-hop tree and the error paths.
- **background delegation** (2026-11-09) — the same tool, no longer only a blocking call.
  `action:"start"` (or `background:true`) returns a job_id while the children run, and
  `action:"status"|"wait"|"collect"|"kill"` reads them; `action:"list"` names the live jobs.
  A fixed depot of `kDelegateMaxJobs` (8) slots, no mutex: Free -> Starting -> Running ->
  Finished -> Free, the last child publishes Finished, and a collector that sees it (acquire)
  reads every result cell. A job copies what a child needs (model, gate, depth, the wire by
  value) and never dereferences the parent Agent, so it outlives the turn that started it.
  `kill` is a signal, not a reap — it sets the job's own stop flag, which the child's wire
  call (`HttpLLM::cancel2`), its shell call (`ShellOptions::cancel2`) and its loop all watch,
  and returns at once; `collect` is the join. `dd_delegate_tests` proves start-returns-first
  (a 600 ms child, a start under 250 ms), status mid-flight, collect, kill-without-waiting,
  the depot bound and slot reuse.
- `dd::limbo` — `ariadne limbo`, the local inference stack: the former `ariadne doctor`, renamed
  2026-11-19 (`src/limbo/`, `tests/limbo_test.cpp`). The in-process level that spawned or adopted an
  engine behind `--limbo [HOST:]PORT` (`2b7017a`) was removed the same day, with its three suites and
  its TSan binary: the harness fronts no engine of its own and dials only the endpoint it is given.
  The Limbo engine itself is rebuilt from scratch outside this repository.

## Definition of done

The plan is finished when every wave is committed, `make test` reports
`0 test binary(ies) failed`, `make doc-audit` is clean over `README.md`, `docs/*.md`, this file and
the gateway plan, `PARITY.md` carries a measured number for each wave, and the two falsified
modules are documented as **not wired on purpose** rather than left in an "unwired" list.

The hand-off invariant is part of done: `src` and `include` carry no mutex, no
`lock_guard` and no `condition_variable`, no cross-thread hand-off uses a queue, and
every `std::deque` left in a header names the one thread that owns it. `make tsan`
covers every site W10 touches, not only the ring.


## W17 — Autonomous execution loop

See [the autonomous loop plan](docs/PLAN-AUTONOMOUS-LOOP.md) for the phase
criteria and runtime contract. The integration probe drives the existing
agent loop through a failed criterion, resume, verified learning, and a
journal-backed lab proposal.
