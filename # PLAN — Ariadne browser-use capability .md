# PLAN — Ariadne browser-use capability (planning only, no code)

Saved as `decision:browser-use-implementation-plan-2026-11-21`; corrected baseline as `fact:ariadne-browser-surface-precise-2026-11-21`.

---

## 0. Objective & definition of done

Ariadne agents get a native `browser` toolset — the 10 tool names already pre-declared in `include/dd/acp/tools.hpp` — driving **one** managed camofox/Firedragon-family instance, with token-bounded state, verified actions, and deterministic guards.

**Done** = all phase exits green · metrics M1–M6 (§8) measured green · `make test` stays green (117+ test bins) · skill published · toolset gated behind config the operator turns on.

## 1. Baseline (measured today)

**Exists — the skeleton was started and left unfilled:**
- 10 tool names + permission kinds pre-declared: `include/dd/acp/tools.hpp:74-78` (navigate=fetch, click/type/scroll/press/back=execute, snapshot/vision/get_images=read), plus `browser_console` in `src/agent/classification.cpp`; asserted by `tests/acp_tools_test.cpp`.
- Camofox identity/state ported: `src/tools/browser_camofox_state.cpp` → `browser_auth/camofox/`, task-scoped `user_id`/`session_key` (uuid5).
- Config plumbing: `harness_config.hpp:379` `"browser"` section; `normalize_browser_cloud_provider` (default `"local"`).
- Extension point: `ToolEntry{name, toolset, schema, handler, check_fn, requires_env, is_async}` + `ToolRegistry::register_tool` (`include/dd/tools/{tool,registry}.hpp`) — tools self-register, precedent `vision_tool.cpp`, `delegate_tool.cpp`.
- Reusable: `dd/net/http.hpp` (HTTP client), `vision_tool.cpp` (screenshot analysis), `url_safety.cpp` / `threat_patterns.cpp` / `website_policy.cpp` (guards).

**Missing — the whole handler layer:**
- No registered `browser_*` handlers, no camofox HTTP client, no snapshot/delta engine, no supervisor.
- Backend not running: nothing on `:9377`, no `camofox` in PATH, and the agent shell **cannot run `docker`** (guard blocks it).

**Reference implementation to port (local):** `/home/alca/.hermes/tools/browser_tool.py` (2,387 lines, the 10 tools + `_BROWSER_SCHEMA_MAP`) and `browser_camofox.py` (592 lines: camofox service `jo-inc/camofox-browser` on `:9377`, per-task session, snapshot paginates at 80k chars, `browser.camofox.managed_persistence`). `browser_cdp_tool.py` exists only as stale `.pyc` → **CDP path is retired upstream; camofox is the live backend.**

## 2. Invariants (non-negotiable, enforced by code not prompt)

- **I1** Exactly one browser instance exists process/container-wise, ever — enforced by the supervisor, proven by M2.
- **I2** Every spawn has an owner and a reaper; 24/7 cron loops must not accumulate (the historical self-DDoS failure).
- **I3** Engine is camofox/Firedragon family only; no chrome/chromium/playwright/puppeteer binary may appear in any launch path (static test).
- **I4** No action result is reported success without a postcondition check (§3-Verify).
- **I5** Per-step state has a hard token budget; overflow pages chunk, never truncate silently.
- **I6** Page content is untrusted input: marked in tool results, never flows into prompts unmarked.
- **I7** No silent fallback to another engine if camofox is unavailable — loud `tool_error`.
- **I8** The 10 ACP names are a contract; adding names is a decision (§10), not a whim.

## 3. Target architecture (components & contracts)

```
model ⇄ ToolRegistry.dispatch("browser_*")
          │
     browser_tools.cpp        — 10 ToolEntry, toolset "browser", schema port,
          │                    arg validation, per-step budget, check_fn=backend up
          ├── browser::Guard ────────────── url vetting, origin policy,
          │                                 injection marking, action counter
          ├── browser::Grounding ────────── resolve chain: selector → a11y-ref → vision,
          │                                 confidence per resolution, selector memory
          │                                          (persisted in browser_auth/camofox/)
          ├── browser::Verify ───────────── intent → click → request → effect,
          │                                 submit-guard, returns verify block per act
          ├── browser::State ────────────── snapshot store (rev-id), node-ref map,
          │                                 delta encoder, 80k pagination, token accounting
          ├── browser::CamofoxClient ────── dd::net::http JSON ↔ :9377, session header
          └── browser::SessionSupervisor ── single-instance, refcount, idle-TTL reap,
                                            single restart on crash, health probe
                                            (owns lifecycle; nobody else spawns)
```

**Contracts (sketch):**
- `CamofoxClient`: verb methods `(session, args) → Json`; transport errors mapped to typed failures (`unavailable | timeout | protocol`); no retries except idempotent reads.
- `State::snapshot()` → `{rev, full?, delta_from?, refs:[{ref,role,label,box,enabled}], tokens}`; `delta(from_rev)` → structural diff, unit-tested for stability of refs across re-renders.
- `Grounding::resolve(target)` → `{ref, method: selector|a11y|vision, confidence}`; low confidence ⇒ escalate to vision (Probe-to-Act), never blind-retry.
- `Verify::check(expected, observed)` → `{ok, checks:[url|dom|request|effect], detail}`; each `browser_click/type/press` returns this block alongside page state.

## 4. Tool surface (fixed 10, toolset `browser`)

| Tool | Args (essence) | Returns (essence) |
|---|---|---|
| `browser_navigate` | url | `{rev, title, url, refs[], verify{nav}}` — ref/delta snapshot |
| `browser_snapshot` | `delta_since?`, `page?` | `{rev, text/delta, refs, tokens, truncated?}` |
| `browser_click` | `ref` \| `selector` | `{rev, refs, verify{url,dom,request}}` |
| `browser_type` | `ref`, `text`, `submit?` | same + submit-guard result |
| `browser_scroll` / `browser_press` / `browser_back` | target/key | `{rev, verify}` |
| `browser_get_images` | — | bounded image metadata list |
| `browser_vision` | — | screenshot → routed via existing `vision_tool` path |
| `browser_console` | — | capped console/network log slice |

Notes: `verify` rides inside every act result (no new tool names needed); snapshots always returned as **delta when a previous rev exists**, full on request or first call; `max_result_size_chars` set per tool from the token budget.

## 5. What it needs

1. **Backend (blocking):** camofox service on `:9377`. Install/lifecycle is an operator action (agent shell can't run docker). Options in §10.
2. **Config keys:** `browser.enabled`, `browser.camofox.url`, `browser.camofox.managed_persistence`, `browser.cloud_provider`, `browser.idle_ttl_s`, `browser.step_token_budget`, `browser.action_budget_per_task`.
3. **Reused code:** `dd/net/http`, `vision_tool`, `url_safety`/`threat_patterns`, `browser_camofox_state`, `ToolRegistry`, tool-output limits.
4. **Phase-0 contract capture:** bring camofox up once, record real endpoint JSON shapes → contract doc (the Python is the spec, the live service is the truth).
5. **Test assets:** a static fixture site (forms, overlay-shift trap, counter, network-beacon page) served on localhost + a fake-camofox stub HTTP server.
6. **Docs:** one skill describing the tool loop, delta usage, verify-first habit, and the I1–I8 rules for subagents.

## 6. Phased delivery (each phase is a merge with its own exit)

- **P0 — Decisions & contract spike (no production code).** Settle §10 decisions; bring camofox up; capture real JSON contracts; ADR written; Hermes token baseline measured for comparison. *Exit: ADR approved, contract doc in repo.*
- **P1 — Skeleton MVP.** `CamofoxClient` + `SessionSupervisor` + `Guard` + 3 tools (`navigate/snapshot/click`), registered under toolset `browser` with `check_fn` = backend health. Tests against stub server. *Exit: stub-driven end-to-end test green in `make test`; no new processes outside supervisor in test run.*
- **P2 — Full surface + state engine.** Remaining 7 tools; node-ref store; delta encoder; pagination; token accounting. *Exit: M1 measured (delta ≤10% of full tokens on fixtures); ACP/classification tests still green.*
- **P3 — Grounding + verification.** Resolve chain, selector memory, verify blocks, submit guard, vision-probe escalation. *Exit: M3 — induced failures (overlay shift, intercepted navigation, double-render) are CAUGHT by verify, not reported as success.*
- **P4 — Hardening + benchmark.** 24h soak (cron-style loop) asserting I1/I2; injection-marking tests; failure modes (service death mid-task → typed error + one restart); full metric run M1–M6. *Exit: all metrics green, log attached.*
- **P5 — Rollout.** Skill published, `tool_search` visibility, config default **off**, operator flips on. *Exit: a real agent task completed end-to-end with the toolset, transcript reviewed.*

Rough sizing (estimates): P0 ~1–2 days (mostly operator latency), P1 ~2–3, P2 ~3–5, P3 ~3–4, P4 ~2–3, P5 ~1.

## 7. Test strategy

- **Unit:** ref stability & delta encode/decode property tests; grounding confidence thresholds; guard policy (origin allowlist, injection markers).
- **Contract:** stub-camofox HTTP server replaying Phase-0 captures — every tool's happy path + typed error paths.
- **Fixture e2e (env-gated for real camofox):** form fill, overlay-shift trap, back/scroll, console capture.
- **Regression:** existing 117 test bins must stay green unchanged (`acp_tools_test`, `tools_camofox_test` especially).
- **Static policy:** build/lint check that no launcher string contains chrome/chromium/playwright/puppeteer tokens (I3).

## 8. Benchmarks & acceptance metrics (measurable, falsifiable)

- **M1** delta snapshot tokens ≤ 10% of full snapshot tokens on fixture pages; full snapshot chunked at 80k, never silent-truncated.
- **M2** 24h cron soak: browser process/container count ≤ 1 at every sample.
- **M3** verify catches ≥ 3/3 induced-deception fixtures (overlay shift, blocked nav, re-render).
- **M4** p95 per-action latency recorded (baseline, no target until measured).
- **M5** fixture task success rate: baseline run, then re-run after P3 changes — report delta, no claims without it.
- **M6** zero forbidden-token launcher paths (static grep test) + zero browser processes survive task end.

## 9. Risks & mitigations

| Risk | Mitigation |
|---|---|
| Camofox install blocked for agent (docker guard) | P0 operator install or allowed launcher; stub keeps P1–P3 unblocked |
| Snapshot schema differs from Python assumptions | P0 contract capture against live service before client coding |
| Token blowup on giant pages | delta + pagination + hard budget (M1) baked in from P2 |
| Prompt injection via page text | I6 marking + deterministic guards only (guards paper: learned guards fail) |
| Hard-rule conflict (container vs "instance") | operator sign-off in P0; supervisor is single point of spawn |
| Session bleed across tasks | task-scoped camofox identity already ported — wire it into every session create |
| Test-suite regression | every phase exits only with full `make test` green |

## 10. Open decisions (blocking ones marked ⛔)

1. ⛔ **Camofox lifecycle:** systemd `--user` service (always-on, simplest I1) vs on-demand spawn with idle-TTL reap? 
2. ⛔ **Install path:** who runs the docker/clone install, given the agent shell blocks `docker`?
3. **Gating default:** toolset `browser` enabled by config only, or per-task opt-in?
4. **Cloud provider:** keep `cloud_provider=local` for now (recommendation: yes, defer cloud)?
5. **New tool names** (e.g. a dedicated `browser_verify`): recommend *no* — verify rides in act results; would require ACP map + test changes.
6. **Retired CDP path:** formally dead (recommendation: yes — matches upstream and I3)?

## 11. Non-goals (this plan explicitly does NOT include)

No coding in this turn · no chrome/CDP resurrection · no MCP-server wrapper (native tools; the HN consensus "the answer is very likely not a MCP server" plus zero-copy reasons) · no benchmark numbers cited from research without measuring them ourselves · no per-worker browser spawning anywhere.

---

Say the word on §10 (1 and 2 are the only true blockers) and execution can start at P0.