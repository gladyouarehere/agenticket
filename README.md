# agenticket

A ticket CLI for coding agents. Tickets are Markdown files in your repo, and the included skill teaches your agent the commands.

Tell your agent "Analyze this codebase and leave a ticket for every bug you find." A few minutes later:

```console
$ agenticket list
tk-aee4eb  open        high     bug         Login accepts expired tokens
tk-c9eb62  open        high     bug         Upload handler never closes the file
tk-ec8d54  open        medium   bug         CSV export drops the last row
tk-19ce01  open        low      bug         Search ignores accented characters
4 tickets
```

The count reflects the current filters. It appears only in the terminal, never in piped output or `--json`.

Then tell one agent, or several at once, "Fix the next ticket." Each one claims a different ticket, fixes it and closes it:

```console
$ agenticket claim --next --by claude
ID:       tk-aee4eb
Title:    Login accepts expired tokens
...
Token:    8caf5bca
...

$ agenticket done tk-aee4eb --by claude --token 8caf5bca --note "Fixed in 4e1d2c0"
tk-aee4eb -> done
```

Each ticket is a plain Markdown file that gets committed with your code, here `.tickets/tk-aee4eb.md`:

```markdown
---
id: tk-aee4eb
type: bug
status: done
priority: high
title: Login accepts expired tokens
created_at: 2026-12-03T14:02:51Z
updated_at: 2026-12-03T14:38:47Z
created_by: claude
depends_on:
---

src/auth/session.ts:88 never checks the exp claim, so old tokens still work.

## Log
- 2026-12-03T14:02:51Z [claude] created
- 2026-12-03T14:20:10Z [claude] claimed (ttl=30m)
- 2026-12-03T14:38:47Z [claude] done: Fixed in 4e1d2c0
```

## Install

```sh
make install          # builds agenticket and installs it to ~/.local/bin
./install-skills.sh   # adds the skill to Claude Code, Codex, OpenCode, Pi and others
```

When contributing to agenticket itself, refresh the binary and skill after each successful push if `agenticket` is already on your `PATH`. Follow the [post-push install command in AGENTS.md](AGENTS.md#refresh-an-existing-installation-after-pushing). No first-time install is required.

You need a POSIX system, `make` and a C compiler. Projects need no setup: the first `add` creates `.tickets/` at the Git root. Commit it like any other directory.

Open [TICKETS.md](TICKETS.md) on GitHub to browse this project's tickets without installing anything. In your own project, commit `TICKETS.md` alongside `.tickets/`. Agenticket generates it on `init` and refreshes it when tickets change. The active table has the same tickets and order as `agenticket list`; done and cancelled tickets are listed separately. Every ID links to the original ticket.

Run `agenticket init` to build or refresh the overview in an existing project, including after deleting ticket files by hand. The overview is a snapshot: a lease that expires without a write is reflected on the next refresh (for example, `agenticket reap`). If `--dir` or `AGENTICKET_DIR` selects a directory not named `.tickets`, the overview lives inside that store instead.

## Details

Commands: `add`, `list`, `show`, `deps`, `claim`, `heartbeat`, `release`, `done`, `cancel`, `reopen`, `update`, `comment`, `stats`, `reap`, `init`. `agenticket <command> --help` lists the options. Every command takes `--json`, and `add --json` also reads a ticket object from stdin.

Types are free-form (`bug`, `improvement`, `idea`, `task`). Priorities are `low`, `medium`, `high` and `critical`. `claim --next` takes the highest priority first, then the oldest ticket.

For review findings, `add --by codex --model astra-6.2 --tag durability` records the reporting agent, the model that found the issue and the kind of bug separately. JSON input accepts `"model":"astra-6.2"`. Omit the model if unknown: `show --json` and `list --all --json` return `null` for unattributed tickets. Older binaries discard the model on write; upgrade all writers first.

After checking a finding, use `update <id> --add-tag confirmed` or `--add-tag false-positive`. Leave unchecked findings untagged; a cancellation alone does not mean a false alarm. `agenticket list --all --tag false-positive --json` includes closed tickets and keeps the original model and category tags for comparison.

Every `add` must declare its direct prerequisites. Use `--depends-on ''` for none, `--depends-on tk-aaaaaa` for one, or `--depends-on tk-aaaaaa,tk-bbbbbb` for several. JSON input takes `"depends_on":[]` or an array of existing ticket IDs. `update <id> --depends-on ...` replaces the whole list; `''` clears it. Self-dependencies, cycles and unknown IDs are rejected.

`agenticket deps <id>` shows each direct prerequisite and its current status. Until **all** are `done`, even `claim <id> --force` fails with the blocking IDs and statuses. `list --available` and `claim --next` skip blocked tickets. Cancelled or missing predecessors do not count as done; reopening one blocks future claims again.

Dependencies live in the `depends_on:` header of `.tickets/<id>.md`. Legacy tickets without it have no recorded dependencies; nothing is inferred from prose. Upgrade **all** agents before recording dependencies: older binaries can ignore them on claim and discard the field on write.

`claim` hands out a lease and a token. The lease lasts `--ttl` (default 30m), and `heartbeat` extends it. On a claimed ticket, `heartbeat`, `release`, `done` and `cancel` need the current token. If an agent dies, its lease runs out and the next `claim` can take the ticket. `reap` writes expired leases back to disk.

Many agents can work at once. Every write holds a lock on `.tickets/.lock` and replaces the file atomically, so two `claim --next` calls never return the same ticket.

Agenticket syncs the temporary file before renaming it and the containing directory afterward. If the file sync fails, the target is not replaced. If the rename succeeds but the directory sync fails, the change is already visible: an otherwise successful command still prints its result (including any claim token), warns on stderr and exits with status **3**. Inspect the ticket before retrying; the last change may not survive a power loss.

Tickets stay portable. On save, absolute paths inside the project become relative (`/home/you/app/src/main.c` becomes `src/main.c`), and other paths under your home directory become `~/...`. Without `--by` or `AGENTICKET_AGENT` the author is `agent`, not your login name, and a claim stores a hash instead of the hostname.

`agenticket` looks for `.tickets/` from the current directory up to the Git root, never beyond it. `--dir DIR` or `AGENTICKET_DIR` points it somewhere else.

Linked Git worktrees automatically use the main checkout's `.tickets/`. Claim or finish a ticket in one worktree and `agenticket` sees it immediately in the others, without a merge or an environment variable. Commit ticket files and the updated `TICKETS.md` from the main checkout; tracked copies in linked worktrees are just snapshots. For a bare repository, linked worktrees share `.tickets/` in the bare repository directory. If you keep Git metadata outside the main checkout with `--separate-git-dir`, use `--dir` to select the same store explicitly.

To keep ticket snapshots out of agent worktrees, use the [worktree setup in the skill](skill/agenticket/SKILL.md#use-one-git-worktree-per-working-agent-not-per-ticket). Git leaves `.tickets/` and `TICKETS.md` out of those working directories without untracking either in the repository.

`install-skills.sh` links `skill/agenticket` into each harness it finds: Claude Code, Codex, OpenCode, Antigravity, Pi, Oh My Pi, Cursor, Windsurf, DeepSeek Harness and the shared `~/.agents/skills`. Pulling this repo then updates the skill. If you installed with `--copy`, run the script again after pulling. It also takes `--all`, `--dry-run` and `--uninstall`.

`make test` runs the test suite, including 40 agents claiming tickets in parallel; it needs Bash, Python 3 and Git. `make test-san` runs the same tests under AddressSanitizer and UBSan.
