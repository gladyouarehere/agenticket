# agenticket

Dependency-aware Markdown tickets for parallel coding agents · C99 CLI with built-in swarm dispatch · No third-party libraries or server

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

Run each agent in its own terminal in the same project. Use another terminal for `agenticket list` while they work.

Commit `.tickets/` and `TICKETS.md` with your code and push them to GitHub.

## Run a swarm

Run `agenticket swarm 5` from your Git checkout for up to five Codex workers. Select other harnesses by name. Each flag takes an optional model and reasoning level.

```sh
agenticket swarm 5 --codex --omp --claude
agenticket swarm 5 --codex gpt-6.2-sol:high --omp openrouter/minimax/minimax-m4 --claude sonnet
```

A bare flag uses that harness's configured model and reasoning level. A model alone, such as `--claude sonnet`, changes only the model. Append `:high` or another level supported by your model to set its reasoning effort. Agenticket translates the level into the native harness option. Model names and aliases come from the harness, including provider-qualified names for Oh My Pi and Pi. Tags such as `:free` and `:8b` stay part of the model name.

Before opening a terminal or claiming a ticket, Agenticket checks every explicitly selected model against the installed harness's model catalog. An unlisted name stops the launch and shows up to five matching choices. Type part of a name or version, such as `--codex te` or `--codex 6.1`. Fragments can appear in any order. For example, `--codex terra-6.1:max` suggests `--codex gpt-6.1-terra:max` when that model is listed. Rerun with the full name to start the swarm. If the catalog is unavailable, the command exits with an error. This check uses model metadata and sends no ticket or inference request. The provider determines runtime access. Custom executable paths handle their own model selection.

The supported flags are `--codex`, `--omp`, `--pi`, `--claude` and `--antigravity` (alias `--agy`). Repeat a flag to use several models from the same harness. Each cycle uses every selected entry once in shuffled order. Configure authentication and permissions in each selected harness before starting. For a custom harness, pass `--worker /path/to/launcher[:MODEL]`. The launcher receives optional `--model MODEL` and the ticket prompt as its final argument. Use `--note "Keep existing flags compatible"` to send every worker a shared instruction.

Starting an interactive swarm grants workspace trust for the selected project. For Claude Code, Agenticket records trust for the main Git checkout in the launching shell's Claude profile before claiming tickets. Each Claude worker uses that same profile, even when Herdr or tmux was opened with another account. Codex and Antigravity receive trust for their assigned worktree for that session. Tool permissions follow your harness settings.

In an interactive terminal the swarm opens Herdr. The first tab, **Supervisor**, is a live dashboard. Running and queued tickets are listed by title. Active rows show elapsed time since the claim and the worker or selected model. Worker tabs are named after their tickets. The queue marks tickets as ready, blocked by prerequisites or awaiting handoff review. Running workers, free slots, completions and failures are local to this swarm. The layout adapts to the terminal size. In Herdr, click a worker under **agents** to enter its native terminal session. You can type follow-up instructions, interrupt a turn, and answer tool permission prompts. In tmux (`--tmux`), select the worker window by its ticket title. The worker receives its ticket as the initial prompt. Once it writes a valid completion report, the swarm ends that session, integrates the result and refills the slot. Exiting a session without a report releases the ticket for review. Use `--plain` for unattended, non-interactive harness execution and text logs. Redirected launches default to plain mode.

```sh
agenticket swarm 2 --claude claude-haiku-5-5
agenticket swarm 2 --herdr-desktop --claude claude-haiku-5-5
agenticket swarm 2 --tmux --claude claude-haiku-5-5
```

Herdr and Herdr Desktop name each swarm space with the worker limit, the selected harnesses, a short run ID and the project folder. For example, `4 Codex-Claude-OMP · 7fa21b · myproject` has four slots shared across three harnesses. Each harness appears once, even when you select several of its models.

Use `--herdr-desktop` to open a local space in the Herdr desktop app. The first tab is **Supervisor**. Click a ticket tab to type directly into its worker. Closing the desktop window leaves the supervisor and workers running in Herdr Core. To stop new assignments, press Ctrl-C in **Supervisor**.

To try the dashboard, run `./tests/test_ui_swarm.sh` from the repository root, or add `--herdr-desktop` or `--tmux` to test that interface. This interactive test uses your configured Claude account to run two real Haiku workers on four sample tickets in a temporary Git repository. Watch the summary ticket move from blocked to running as its prerequisites finish. The dashboard stays open for inspection. After all four tickets finish, the printed demo checkout contains a `summary.txt` reading `3 trails, 19 km`.

Each swarm has its own worker limit. Two instances of `agenticket swarm 4` in the same checkout can work on eight distinct tickets at once. They share the queue and claim each ticket atomically. Each assignment runs in its own linked Git worktree, renews its lease, commits the files reported by the harness using your Git identity and integrates them locally into the starting branch before marking the ticket done. Keep the launching checkout on that branch. Swarms require an existing Git commit and the checkout's shared `.tickets/` store.

By default, the supervisor fetches the launching branch's configured upstream at startup. Before reading the queue for new assignments, it incorporates the locally known upstream revision into the launching branch. Workers see published changes and local commits. A branch without an upstream uses its local commit. If Git cannot combine the histories or update the checkout safely, dispatch stops before claiming new work.

If you prefer to keep the launch checkout at its current revision, you can designate a separate integration worktree. For example, with `main` tracking `origin/main`, run this optional setup once:

```sh
git worktree add --no-track -b swarm/release ../swarm-release origin/main
git config --local branch.main.agenticketIntegration swarm/release
```

You can then run the usual `agenticket swarm` command from `main`. The supervisor combines the upstream revision with local commits on `swarm/release` and integrates completed tickets there. Publishing the integration branch is a separate Git operation.

**Press Ctrl-C in Supervisor to stop dispatching.** The supervisor exits immediately. Already assigned workers finish their tickets independently, including lease renewal and integration. Detaching from the multiplexer leaves dispatch running. An idle supervisor waits for new work. Use `--once` to drain the ready queue and exit.

The supervisor prints a run directory next to the checkout with a persistent log for each ticket. A worker error, missing completion report or merge conflict releases the claim and preserves the worktree and branch for inspection. Use `git worktree list` to locate interrupted work for the recovery workflow below. Completed workers' worktrees are removed after integration.

## Install

From the repository root, install the CLI and bundled skill for your detected harnesses. Building requires Make and a C99 compiler. The skill installer uses Bash. Running a swarm also requires Git and the selected harness executables. The terminal views require Herdr or tmux. The desktop view requires a graphical session with `herdr-app` and `hc` on PATH.

```sh
make install
./install-skills.sh --copy
```

Keep `~/.local/bin` on your `PATH`. The ticket CLI is tested on Linux and cross-compiled for macOS (Apple Silicon and Intel). Linked worktree discovery uses Git.

Supported harnesses: Claude Code, Codex, OpenCode, Antigravity, Pi, Oh My Pi, Cursor, Windsurf and DeepSeek Harness, plus the shared `~/.agents/skills` directory.

<details>
<summary>Ticket storage, commands and concurrency details</summary>

The first `add` creates `.tickets/`. Commit the Markdown tickets alongside your code.

Open [TICKETS.md](TICKETS.md) on GitHub to browse this project's tickets without installing anything. In your own project, commit `TICKETS.md` alongside `.tickets/`. Agenticket generates it on `init` and refreshes it when tickets change. The active table has the same tickets and order as `agenticket list`; done and cancelled tickets are listed separately. Every ID links to the original ticket.

Run `agenticket init` to build or refresh the overview in an existing project, including after deleting ticket files by hand. The overview is a snapshot: a lease that expires without a write is reflected on the next refresh (for example, `agenticket reap`). If `--dir` or `AGENTICKET_DIR` selects a directory not named `.tickets`, the overview lives inside that store instead.

### Commands

Ticket commands: `add`, `list`, `show`, `deps`, `claim`, `workspace`, `heartbeat`, `release`, `done`, `cancel`, `reopen`, `update`, `comment`, `stats`, `reap`, `init`. `agenticket <command> --help` lists the options. Every ticket command takes `--json`, and `add --json` also reads a ticket object from stdin.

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

Linked Git worktrees automatically use the main checkout's `.tickets/`. Claim or finish a ticket in one worktree and `agenticket` sees it immediately in the others, without a merge or an environment variable. Commit ticket files and the updated `TICKETS.md` from the main checkout; tracked copies in linked worktrees are just snapshots. For a bare repository, linked worktrees share `.tickets/` in the bare repository directory. If you keep Git metadata outside the main checkout with `--separate-git-dir`, use `--dir` to select the same store explicitly.

To keep ticket snapshots out of agent worktrees, use the [worktree setup in the skill](skill/agenticket/SKILL.md#use-one-git-worktree-per-working-agent-not-per-ticket). Git leaves `.tickets/` and `TICKETS.md` out of those working directories without untracking either in the repository.

The [skill installer](install-skills.sh) also accepts `--all`, `--dry-run` and `--uninstall`.

`make test` runs the test suite, including 40 agents claiming tickets in parallel; it needs Bash, Python 3 and Git. `make test-san` runs the same tests under AddressSanitizer and UBSan.

</details>

## License

[MIT](LICENSE)

**Note:** Agenticket coordinates agents working in parallel on one project on one machine. Linked worktrees share a local ticket queue. Pushing tickets to Git shares their history, but does not coordinate live claims across machines.
