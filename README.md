# agenticket

A tiny, zero-dependency, git-friendly local ticket CLI built in pure C99 for AI agents.

- **Single C99 file, zero external dependencies:** `cc -std=c99 -O2 agenticket.c -o agenticket` (~85 KB binary).
- **Git-friendly storage:** One human-readable Markdown file per ticket in `.tickets/<id>.md` with collision-free random IDs (`tk-7a3f9c`) and clean diffs.
- **No daemon required:** Stateless CLI like `grep`.
- **Safe for parallel & crashing agents:**
  - POSIX `fcntl(F_SETLKW)` locking + atomic temp-file `rename()` so hundreds of agents can call `claim --next` simultaneously with zero collisions.
  - **TTL leases (`--ttl 30m`, `1h`, etc.):** If an agent crashes or stops, its lease expires automatically. `list`/`show` detect expiration without writing, and `claim` atomically reclaims expired tickets.
  - **Optional same-host PID check (`--pid $$`):** Immediately detects exited local processes without waiting for TTL expiration.
  - **Fencing tokens (`--token`):** `heartbeat`, `release`, `done` and `cancel` require the current token on a claimed ticket. An expired token cannot renew or complete a claim. Use `--force` only to deliberately override a lease.
- **JSON in & out:** `--json` supported on every command, plus piped JSON input on `add`.

## Build & Install

Build on a POSIX system with `make` and a C99 compiler. The test script also uses Bash, Python 3 and Git.

```bash
make install          # installs binary to ~/.local/bin/agenticket
./install-skills.sh   # installs skill for all detected harnesses
# or both at once:
make install-all
```

For an existing project, run `agenticket init` from anywhere inside its Git checkout, then commit `.tickets/` with your project. You can also skip `init`: the first `add` creates the store. Lookup stops at the nearest Git root, so a nested checkout cannot accidentally use its parent's tickets. To share a different store explicitly, use `--dir DIR` or `AGENTICKET_DIR`.

Run tests (including AddressSanitizer + UndefinedBehaviorSanitizer & 40-worker concurrency stress test):

```bash
make test
make test-san
```

## Quick Reference

```bash
# Initialize .tickets/ (optional; `add` auto-creates it)
agenticket init

# Create tickets
agenticket add --type bug --priority high --title "Fix parser crash" --body "Repro..." --tag parser --json
printf '{"type":"idea","priority":"medium","title":"Add caching","tags":["perf"]}' | agenticket add --json

# Inspect tickets
agenticket stats --json
agenticket list --available --json
agenticket list --available --type bug --json
agenticket show tk-7a3f9c --json

# Claim next highest-priority open (or expired) ticket
agenticket claim --next --type bug --by agent-1 --ttl 30m --pid $$ --json

# Extend lease if work takes longer
agenticket heartbeat tk-7a3f9c --by agent-1 --token <token> --ttl 1h --json

# Release cleanly if blocked or hitting a limit
agenticket release tk-7a3f9c --by agent-1 --token <token> --note "Blocked on API change" --json

# Complete ticket
agenticket done tk-7a3f9c --by agent-1 --token <token> --note "Fixed in commit abc1234" --json

# Flush expired leases back to status: open on disk (optional)
agenticket reap --dry-run --json
agenticket reap --json
```

## Installing the Skill Across Harnesses

`./install-skills.sh` detects installed harnesses and links `skill/agenticket/` into each one:

- Shared standard (`~/.agents/skills`)
- Claude Code (`~/.claude/skills`)
- Codex (`~/.codex/skills`)
- Antigravity (`~/.gemini/config/skills`)
- Oh My Pi (`~/.omp/agent/skills`)
- Pi (`~/.pi/agent/skills`)
- OpenCode (`~/.config/opencode/skills`)
- Cursor & Windsurf (if present)
- DeepSeek Harness (`$DSH_HOME/skills` or `~/.dsh/skills` by default)

Options: `--symlink` (default), `--copy`, `--all`, `--dry-run`, `--uninstall`.
