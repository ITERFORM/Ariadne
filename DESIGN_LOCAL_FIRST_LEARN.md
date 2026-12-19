# Local-First Learn Ledger Design

## Problem
Currently, ariadne uses a single shared learn ledger at `~/ariadne/learn/`. When two ariadne instances run, the second gets a flock error and degrades to "learning off". The operator wants:

1. Each ariadne instance gets its own local learn directory (`--home` based)
2. When an instance exits cleanly, it merges its learnings into the main ledger
3. Local files are cleaned up (no "crapshit everywhere")

## Design

### Architecture
```
~/ariadne/learn/           # MAIN ledger (shared, always exists)
  LOCK
  seg-00000001.jnl
  seg-00000002.jnl
  report.md

~/projects/ariadne/learn/  # LOCAL ledger (per-instance, created on startup)
  LOCK                      # local lock (not shared)
  seg-*.jnl                # local journal segments
  PENDING_MERGE            # marker: "this instance has unmerged learnings"

~/projects/ariadne/        # LOCAL working dir
  learn/                   # local ledger (above)
  # other working files...
```

### Lifecycle

**Startup:**
1. ariadne checks if `--home` is set (or uses cwd)
2. If `--home` != main install dir:
   - Create `<home>/learn/` directory
   - Open local ledger (no flock on main)
   - Write `PENDING_MERGE` marker
   - If main ledger exists and is accessible, load it read-only for context
3. If `--home` == main install dir (or no `--home`):
   - Use main ledger as before (single-writer mode)

**During run:**
- All learnings go to local ledger
- No contention with other instances

**Shutdown (clean exit):**
1. If local ledger exists and `PENDING_MERGE` marker present:
   - Try to acquire flock on main ledger
   - If successful:
     - Replay local journal segments into main
     - Remove `PENDING_MERGE` marker
     - Remove local `learn/` directory
   - If flock fails (another instance is merging):
     - Leave `PENDING_MERGE` marker
     - Next instance to exit will try again
     - Log warning: "local learnings not merged (main ledger busy)"
2. If main ledger doesn't exist:
   - Copy local ledger to main location
   - Remove local `learn/` directory

**Crash recovery:**
- On next startup, check for `PENDING_MERGE` markers in known `--home` dirs
- If found, try to merge (same as shutdown)

### Implementation Plan

1. **Ledger changes (src/learn/ledger.cpp):**
   - Add `Ledger::open_local(const fs::path& local_dir, const fs::path& main_dir)` 
   - Add `Ledger::merge_into_main(const fs::path& main_dir)` — replays journal, removes PENDING_MERGE
   - Add `Ledger::has_pending_merge() const`

2. **LearnService changes (src/learn/service.cpp):**
   - Detect if running with `--home` != main install
   - If so, open local ledger instead of main
   - Add shutdown hook to merge

3. **dd_tui.cpp changes:**
   - Pass `--home` context to LearnService
   - Add shutdown merge logic (atexit or explicit cleanup)

4. **Cleanup:**
   - Remove local `learn/` directory after successful merge
   - Log merge status

### Edge Cases

**What if main ledger is busy during shutdown?**
- Leave `PENDING_MERGE` marker
- Next instance to exit will try to merge
- Log warning but don't fail

**What if local journal is corrupted?**
- Log error, keep `PENDING_MERGE` marker
- Manual intervention needed

**What if main ledger doesn't exist?**
- Copy local ledger to main location
- This is the "first instance" case

**What if multiple instances crash?**
- Multiple `PENDING_MERGE` markers
- Next startup scans for them, merges in sequence

### Testing

1. Start two ariadne instances with different `--home`
2. Both learn something
3. Exit both cleanly
4. Verify main ledger has both sets of learnings
5. Verify local `learn/` dirs are gone

### Migration

For existing installs:
- Main ledger at `~/ariadne/learn/` stays as-is
- New instances with `--home` get local ledgers
- First clean exit merges local into main

## Why This Works

- **No contention:** each instance has its own journal, no flock on shared dir during run
- **Graceful degradation:** if merge fails, learnings are preserved in `PENDING_MERGE`
- **Clean cleanup:** local files removed after successful merge
- **Crash-safe:** markers survive crashes, next instance retries
- **Backward compatible:** main install without `--home` works as before

## Alternatives Considered

1. **Multi-writer journal with operation-scoped locks**
   - Rejected 2026-12-15 as "too complex"
   - Would require changing journal format, seq allocation, compaction

2. **Central merge daemon**
   - Adds a new process to manage
   - More complexity, more failure modes

3. **Shared journal with pid-based locking**
   - Still has contention windows
   - Doesn't solve the "second instance degrades" problem

Local-first with merge-on-exit is the simplest solution that solves the problem.