# agenticket

A ticket CLI for coding agents. Tickets are Markdown files in your repo, and the included skill teaches your agent the commands.

You tell your agent "That flaky test isn't part of this task, leave a ticket for it." It runs:

```console
$ agenticket add --by claude --type bug --priority high \
    --title "test_upload fails about 1 in 10 runs" \
    --body "Seen in CI on main. Likely the fixed sleep in tests/test_upload.py:41."
tk-f7cce5
```

Later, in a fresh session, you say "Work on the next ticket."

```console
$ agenticket list
tk-f7cce5  open        high     bug         test_upload fails about 1 in 10 runs
tk-415d61  open        medium   idea        Cache parsed config between runs

$ agenticket claim --next --by codex
ID:       tk-f7cce5
Title:    test_upload fails about 1 in 10 runs
...
Claimed:  codex until 2026-12-04T09:44:10Z (30m left)
Token:    b289c120
...

$ agenticket done tk-f7cce5 --by codex --token b289c120 --note "Replaced the sleep with polling, fixed in 4e1d2c0"
tk-f7cce5 -> done
```

The ticket is a plain file that gets committed with the fix:

```console
$ cat .tickets/tk-f7cce5.md
---
id: tk-f7cce5
type: bug
status: done
priority: high
title: test_upload fails about 1 in 10 runs
created_at: 2026-12-03T16:02:51Z
updated_at: 2026-12-04T09:31:47Z
created_by: claude
---

Seen in CI on main. Likely the fixed sleep in tests/test_upload.py:41.

## Log
- 2026-12-03T16:02:51Z [claude] created
- 2026-12-04T09:14:10Z [codex] claimed (ttl=30m)
- 2026-12-04T09:31:47Z [codex] done: Replaced the sleep with polling, fixed in 4e1d2c0
```

## Install

```sh
make install          # builds agenticket and installs it to ~/.local/bin
./install-skills.sh   # adds the skill to Claude Code, Codex, OpenCode, Pi and others
```

You need a POSIX system, `make` and a C compiler. Projects need no setup: the first `add` creates `.tickets/` at the Git root. Commit it like any other directory.

## Details

Commands: `add`, `list`, `show`, `claim`, `heartbeat`, `release`, `done`, `cancel`, `reopen`, `update`, `comment`, `stats`, `reap`, `init`. `agenticket <command> --help` lists the options. Every command takes `--json`, and `add --json` also reads a ticket object from stdin.

Types are free-form (`bug`, `improvement`, `idea`, `task`). Priorities are `low`, `medium`, `high` and `critical`. `claim --next` takes the highest priority first, then the oldest ticket.

`claim` hands out a lease and a token. The lease lasts `--ttl` (default 30m), and `heartbeat` extends it. On a claimed ticket, `heartbeat`, `release`, `done` and `cancel` need the current token. If an agent dies, its lease runs out and the next `claim` can take the ticket. `reap` writes expired leases back to disk.

Many agents can work at once. Every write holds a lock on `.tickets/.lock` and replaces the file atomically, so two `claim --next` calls never return the same ticket.

Tickets stay portable. On save, absolute paths inside the project become relative (`/home/you/app/src/main.c` becomes `src/main.c`), and other paths under your home directory become `~/...`. Without `--by` or `AGENTICKET_AGENT` the author is `agent`, not your login name, and a claim stores a hash instead of the hostname.

`agenticket` looks for `.tickets/` from the current directory up to the Git root, never beyond it. `--dir DIR` or `AGENTICKET_DIR` points it somewhere else.

`install-skills.sh` links `skill/agenticket` into each harness it finds: Claude Code, Codex, OpenCode, Antigravity, Pi, Oh My Pi, Cursor, Windsurf, DeepSeek Harness and the shared `~/.agents/skills`. Pulling this repo then updates the skill. If you installed with `--copy`, run the script again after pulling. It also takes `--all`, `--dry-run` and `--uninstall`.

`make test` runs the test suite, including 40 agents claiming tickets in parallel; it needs Bash, Python 3 and Git. `make test-san` runs the same tests under AddressSanitizer and UBSan.
