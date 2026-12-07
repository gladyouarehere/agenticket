# agenticket

Dependency-aware Markdown tickets for parallel coding agents · One C file · No third-party libraries or server

```console
$ codex "Please turn DESIGN.md into tickets."
$ agenticket list
tk-a12bc3  open        high     task        Add CSV export
tk-d45ef6  open        medium   bug         Date filter skips the last day
tk-f78ab9  open        low      task        Add a dark theme
3 tickets
```

```console
$ claude "Please work on a ticket."
$ agenticket list
tk-a12bc3  in_progress high     task        Add CSV export [@claude ttl:30m]
tk-d45ef6  open        medium   bug         Date filter skips the last day
tk-f78ab9  open        low      task        Add a dark theme
3 tickets
```

```console
$ omp "Please work on a ticket."
$ agenticket list
tk-a12bc3  in_progress high     task        Add CSV export [@claude ttl:29m]
tk-d45ef6  in_progress medium   bug         Date filter skips the last day [@omp ttl:30m]
tk-f78ab9  open        low      task        Add a dark theme
3 tickets
```

Run each agent in its own terminal with its own linked worktree for implementation. Use another terminal for `agenticket list` while they work. See the [Claude Code worktree setup](#claude-code-ticket-worktrees) for ordinary ticket prompts and delegation.

Commit `.tickets/` and `TICKETS.md` with your code and push them to GitHub.

## Run a swarm

In an interactive terminal, `agenticket swarm N` opens Herdr by default and keeps up to N workers busy on ready tickets.

```sh
agenticket swarm 3 --codex
agenticket swarm 3 --herdr-desktop --codex gpt-6.1-terra:max --claude sonnet
agenticket swarm 3 --tmux --omp openrouter/minimax/minimax-m4
```

If you select multiple harnesses or models, the swarm uses each once per round in shuffled order.

Swarm workers start without approval prompts or sandbox, so they can test, commit and push on their own. This applies only to the worker processes the swarm starts; your normal Codex, Claude Code and Antigravity sessions keep their own settings. Each worker runs with your user account's full rights. Add `--no-full-access` to keep each harness's configured approval policy for the workers instead.

```sh
agenticket swarm 3 --codex gpt-6.2-sol:high --no-full-access
```

| Harness | Flag passed to each worker |
|---|---|
| Codex | `--dangerously-bypass-approvals-and-sandbox` |
| Claude Code | `--dangerously-skip-permissions` |
| Antigravity | `--dangerously-skip-permissions` |
| OMP | `--auto-approve` |
| Pi, `--worker` | none |

```console
$ agenticket swarm 3 --codex 6.2-sol:high
swarm: codex model '6.2-sol' not found.
       Did you mean --codex gpt-6.2-sol:high?
```

In Herdr (`--herdr`, the default), a worker session closes on its own after its ticket leaves `in_progress`. The supervisor hands the pane's status back to Herdr and waits until Herdr has reported the session idle or done, and the pane unfocused, for 60 seconds without a break. A working or blocked session is never closed. Before closing, the supervisor fetches the upstream of the swarm branch and compares the ticket's `status:` there with the store. If the record is missing or differs, it prompts the session once to commit and push it. If the record is still unpublished at close, the worker log and the supervisor show a warning. Closing ends the harness and all of its child processes, including background shells in their own session. The tab then closes, and the worker log records the session ID with a resume command such as `claude --resume <id>`. A session that has not closed after 30 minutes stays open, and its slot is freed. With `--herdr-desktop` or `--tmux`, the slot is freed as soon as the ticket leaves `in_progress` and the session stays open. `--plain` workers exit when they finish.

For testing, `AGENTICKET_SWARM_IDLE_GRACE`, `AGENTICKET_SWARM_CLOSE_CAP` and `AGENTICKET_SWARM_POLL_INTERVAL` override the idle period (60), the 30-minute limit (1800) and the Herdr poll interval (2), in seconds.

## Install

Install the CLI and bundled skill from the repository root with Make, a C99 compiler and Bash.

```sh
make install
./install-skills.sh --copy
```

Keep `~/.local/bin` on your `PATH`. The ticket CLI is tested on Linux and cross-compiled for macOS (Apple Silicon and Intel). Linked worktree discovery uses Git.

Supported harnesses: Claude Code, Codex, OpenCode, Antigravity, Pi, Oh My Pi, Cursor, Windsurf and DeepSeek Harness, plus the shared `~/.agents/skills` directory.

### Claude Code ticket worktrees

The installer puts the skill in `$CLAUDE_CONFIG_DIR/skills/agenticket` when that variable is set, and in `~/.claude/skills/agenticket` otherwise. If `claude` is the Omarchy account launcher, the installer asks Omarchy for the active account's directory. Run the installer with the same profile that runs Claude Code: Claude Code does not load skills from another profile's directory. In a new session, `/skills` lists `agenticket` and `/agenticket` invokes it. Without the slash command, Claude loads the skill when it judges a request relevant from the skill's description. See [Claude Code skills](https://code.claude.com/docs/en/skills).

To apply the worktree workflow to every ticket prompt, add it to the `CLAUDE.md` at your project root. Claude Code loads that file at the start of every session. For example:

```markdown
## Tickets

For any request to take, implement or delegate tickets, invoke the `agenticket` skill before building, testing, editing or delegating.

Claim first. Then, before any build, test or edit, including baseline checks, move into a dedicated linked worktree: use `EnterWorktree`, or reuse a worktree already assigned to you. Verify it with `git rev-parse --absolute-git-dir` and `git rev-parse --path-format=absolute --git-common-dir` (the paths must differ) and register it for each ticket with `agenticket workspace <id> --token <token>`. Never build, test or edit in the main checkout.

When delegating with the Agent tool, set `isolation: "worktree"` on every worker. Give each worker its ticket ID and claim token, and have it verify and register its own worktree before any build, test or edit. If isolation is unavailable, implement in your own verified worktree instead.
```

This repository's [`CLAUDE.md`](CLAUDE.md) holds the same rules. Claude Code creates its worktrees under `.claude/worktrees/`, so add `/.claude/worktrees/` to `.gitignore`. New worktrees branch from the remote's default branch, or from the current commit if there is no remote. To branch from the current commit when you integrate on another branch, set `"worktree": {"baseRef": "head"}` in your Claude Code settings. A [custom subagent](https://code.claude.com/docs/en/sub-agents) with `isolation: worktree` in its frontmatter always runs in a worktree of its own.

To start the coordinator in a worktree before it reads the prompt, use `--worktree` with a name. A name that already exists reopens that worktree.

```sh
claude --worktree tickets --settings '{"worktree":{"baseRef":"head"}}' "Please work on the open tickets."
```

While a session runs in such a worktree, Claude Code refuses its file edits in the main checkout, its commands that run there and its git commands aimed at it. The same checks apply to its subagents. They do not cover files that other shell commands write, such as `cp` into the main checkout; that needs Claude Code's sandbox. See [how Claude Code enforces isolation](https://code.claude.com/docs/en/worktrees#how-claude-code-enforces-isolation). Such a session can claim and close tickets, and it can publish their records with `agenticket publish`, which commits onto the fetched upstream without the main checkout's index or files. It cannot merge into the main checkout; do that from the main checkout afterwards. For workers that Agenticket starts in worktrees it prepares, run `agenticket swarm 2 --claude` from the intended integration branch.

<details>
<summary>Ticket storage, commands and concurrency details</summary>

The first `add` creates `.tickets/`. Commit the Markdown tickets alongside your code.

Open [TICKETS.md](TICKETS.md) on GitHub to browse this project's tickets without installing anything. In your own project, commit `TICKETS.md` alongside `.tickets/`. Agenticket generates it on `init` and refreshes it when tickets change. The active table has the same tickets and order as `agenticket list`; done and cancelled tickets are listed separately. Every ID links to the original ticket.

Run `agenticket init` to build or refresh the overview in an existing project, including after deleting ticket files by hand. The overview is a snapshot: a lease that expires without a write is reflected on the next refresh (for example, `agenticket reap`). If `--dir` or `AGENTICKET_DIR` selects a directory not named `.tickets`, the overview lives inside that store instead.

### Commands

Ticket commands: `add`, `list`, `show`, `deps`, `claim`, `workspace`, `heartbeat`, `release`, `done`, `cancel`, `reopen`, `update`, `comment`, `stats`, `reap`, `init`, `publish`. `agenticket <command> --help` lists the options. Every ticket command takes `--json`, and `add --json` also reads a ticket object from stdin.

Types are free-form (`bug`, `improvement`, `idea`, `task`). Priorities are `low`, `medium`, `high` and `critical`. `claim --next` takes the highest priority first, then the oldest ticket.

For review findings, `add --by codex --model astra-6.2 --tag durability` records the reporting agent, the model that found the issue and the kind of bug separately. JSON input accepts `"model":"astra-6.2"`. Omit the model if unknown: `show --json` and `list --all --json` return `null` for unattributed tickets. Older binaries discard the model on write; upgrade all writers first.

After checking a finding, use `update <id> --add-tag confirmed` or `--add-tag false-positive`. Leave unchecked findings untagged; a cancellation alone does not mean a false alarm. `agenticket list --all --tag false-positive --json` includes closed tickets and keeps the original model and category tags for comparison.

Every `add` must declare its direct prerequisites. Use `--depends-on ''` for none, `--depends-on tk-aaaaaa` for one, or `--depends-on tk-aaaaaa,tk-bbbbbb` for several. JSON input takes `"depends_on":[]` or an array of existing ticket IDs. `update <id> --depends-on ...` replaces the whole list; `''` clears it. Self-dependencies, cycles and unknown IDs are rejected.

`agenticket deps <id>` shows each direct prerequisite and its current status. Until **all** are `done`, even `claim <id> --force` fails with the blocking IDs and statuses. `list --available` and `claim --next` skip blocked tickets. Cancelled or missing predecessors do not count as done; reopening one blocks future claims again.

Dependencies live in the `depends_on:` header of `.tickets/<id>.md`. Legacy tickets without it have no recorded dependencies; nothing is inferred from prose. Upgrade **all** agents before recording dependencies: older binaries can ignore them on claim and discard the field on write.

`claim` hands out a lease and a token. The lease lasts `--ttl` (default 30m), and `heartbeat` extends it. On a claimed ticket, `heartbeat`, `release`, `done` and `cancel` need the current token. If an agent dies, its lease runs out and the next `claim` can take the ticket. `reap` writes expired leases back to disk.

**Resuming interrupted work:** Claim first, then run `agenticket workspace <id> --token TOKEN` from the linked worktree before editing. This records the branch, not a machine-local path. Use `agenticket comment` when there is a finding, partial fix or test result worth handing over; include the next step. On takeover, `claim` shows the previous owner, reason, branch and last reported note directly (`handoff` in JSON), even after `reap`. No note does not mean no work was done.

Find the branch in `git worktree list --porcelain`, check its actual files, and continue in the same worktree once you know no worker is still writing there. Expiry alone is not proof of that. Registration neither locks the worktree nor backs up uncommitted changes. See the [recovery workflow](skill/agenticket/SKILL.md#use-one-git-worktree-per-working-agent-not-per-ticket).

Many agents can work at once. Every write holds a lock on `.tickets/.lock` and replaces the file atomically, so two `claim --next` calls never return the same ticket.

Agenticket syncs the temporary file before renaming it and the containing directory afterward. If the file sync fails, the target is not replaced. If the rename succeeds but the directory sync fails, the change is already visible: an otherwise successful command still prints its result (including any claim token), warns on stderr and exits with status **3**. Inspect the ticket before retrying; the last change may not survive a power loss.

Tickets stay portable. On save, absolute paths inside the project become relative (`/home/you/app/src/main.c` becomes `src/main.c`), and other paths under your home directory become `~/...`. Without `--by` or `AGENTICKET_AGENT` the author is `agent`, not your login name, and a claim stores a hash instead of the hostname.

`agenticket` looks for `.tickets/` from the current directory up to the Git root, never beyond it. `--dir DIR` or `AGENTICKET_DIR` points it somewhere else.

Linked Git worktrees automatically use the main checkout's `.tickets/`. Claim or finish a ticket in one worktree and `agenticket` sees it immediately in the others, without a merge or an environment variable. Tracked copies in linked worktrees are just snapshots. For a bare repository, linked worktrees share `.tickets/` in the bare repository directory. If you keep Git metadata outside the main checkout with `--separate-git-dir`, use `--dir` to select the same store explicitly.

To share ticket changes, run `agenticket publish <id>[,<id>...] --push` from any checkout of the project. It fetches the upstream of the main checkout's branch (or `--onto origin/main`) and commits on its tip only those tickets' files and their `TICKETS.md` rows; other rows stay as they are upstream. Other agents' unpublished ticket changes stay local, and the main checkout's HEAD, index and files are never touched, even when it is behind. The push is fast-forward only; if the branch moved, `publish` fetches and rebuilds, up to 3 attempts. Without `--push` it prints the commit and the push command. `--author "Name <email>"` sets author and committer. A record already upstream reports `already_published` without a commit. The `--json` result has `ids`, `target`, `tip`, `commit`, `pushed`, `already_published`, `attempts` and `failed_urls`, the push URLs that did not take the commit.

To keep ticket snapshots out of agent worktrees, use the [worktree setup in the skill](skill/agenticket/SKILL.md#use-one-git-worktree-per-working-agent-not-per-ticket). Git leaves `.tickets/` and `TICKETS.md` out of those working directories without untracking either in the repository.

The [skill installer](install-skills.sh) also accepts `--all`, `--dry-run` and `--uninstall`.

`make test` runs the test suite, including 40 agents claiming tickets in parallel; it needs Bash, Python 3 and Git. `make test-san` runs the same tests under AddressSanitizer and UBSan.

</details>

## License

[MIT](LICENSE)

**Note:** Agenticket coordinates agents working in parallel on one project on one machine. Linked worktrees share a local ticket queue. Pushing tickets to Git shares their history, but does not coordinate live claims across machines.
