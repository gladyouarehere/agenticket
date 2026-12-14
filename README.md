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

Run each agent in its own terminal with its own linked worktree for implementation. Use another terminal for `agenticket list` while they work.

Use `agenticket publish <id> --push` to share a ticket without committing other workers’ pending edits.

## Run a swarm

In an interactive terminal, `agenticket swarm N` opens Herdr by default and keeps up to N workers busy on ready tickets.

```sh
agenticket swarm 3 --codex
agenticket swarm 3 --herdr-desktop --codex gpt-6.1-terra:max --claude sonnet
agenticket swarm 3 --tmux --omp openrouter/minimax/minimax-m4
```

The selected queue needs **one ready ticket** to start, even with `--once`.
After syncing the launch branch, Agenticket checks the queue before contacting
a model or opening a terminal. If nothing can start, it exits with status 1
and explains whether the queue is empty, every ticket is claimed, or work
is waiting on prerequisites. A larger worker count is fine. If you select
multiple harnesses or models, the swarm uses each once per round in shuffled order.

### Find what is blocking work

Read the current local queue without fetching, claiming work or opening a window.
You can run these commands while a supervisor is working.

```sh
agenticket swarm --explain
agenticket swarm --explain --test
agenticket swarm --explain --test --isolated
```

In this example, a single unclaimed bug is holding up two ordinary tests.

```console
$ agenticket swarm --explain --test
ordinary tests   0 ready   2 blocked   0 claimed
All 2 blocked tickets depend on tk-123abc
  tk-789abc  blocked, unclaimed  Check the export
    -> tk-123abc  coding  ready, unclaimed  Repair export  (filed by tester)
  tk-456abc  blocked, unclaimed  Sign off
    -> tk-789abc  ordinary tests  blocked, unclaimed  Check the export  (filed by tester)
Ready elsewhere   1 coding
```

Each arrow points to an unfinished prerequisite. Follow the arrows across
queues to find the work that can proceed. In this example a coding worker
can take `tk-123abc`. When a ticket is claimed, the report names its current
worker. The handoff and filing credits describe earlier actions. Use
`agenticket show ID` for the history, including who set the dependency list
on new or updated tickets. Missing and cancelled prerequisites need review.

After a swarm starts, it keeps watching even if every remaining ticket
becomes blocked. The dashboard shows the blockers and work ready in other
queues. On a short screen the first blocker and the number of others fit
on one line. Use `--explain` to see the full list. Plain output reports
changes as they happen. When a prerequisite closes, the supervisor can
assign newly eligible work. A finite `--once` run exits after draining
available work.

### Choose workers

Built-in workers run unattended with your account's full rights. Use a checkout you trust. Workers decide routine questions themselves and default to yes for setup within the ticket's scope. Use `--no-full-access` to keep the harness's configured approval policy and omit these instructions.

```sh
agenticket swarm 3 --codex gpt-6.2-sol:high --no-full-access
```

| Harness | Default swarm behavior |
|---|---|
| Codex | `--dangerously-bypass-approvals-and-sandbox`. Interactive workers skip the full-access warning, update check and rate-limit model suggestion. |
| Claude Code | `--dangerously-skip-permissions` with the startup acknowledgment, project MCP server approval and unattended tool policy in `--settings`. |
| Antigravity | `--dangerously-skip-permissions` and session trust for the interactive checkout. |
| OMP | `--auto-approve`. Interactive workers skip first-run setup, update checks and the ask tool. |
| Pi | `--approve` trusts project files for this run. |
| Custom `--worker` | The launcher controls approvals and receives the original ticket prompt. |

Sign in to each harness before launching. Claude tabs keep workspace trust and startup choices private while sharing the selected profile's sign-in, skills and project transcripts. Full-access tabs enable supported language servers already on `PATH`, including `rust-analyzer`, without an install dialog or a global plugin installation. The pane removes its temporary settings when it exits. Managed restrictions still apply.

Claude Code handles login and token refresh in the original credential store. Agenticket passes the store location through `CLAUDE_SECURESTORAGE_CONFIG_DIR` so all tabs use the same refresh lock and see replacement credentials. It honors an explicit value, including an empty value for the default login. Otherwise it selects the launcher's Claude profile. This requires a Claude Code version that supports that variable (verified on Linux with 2.1.346). If Claude asks for a fresh login, sign in once in the same profile and retry any interrupted request in its existing tab. Already running tabs keep their launch settings.

```console
$ agenticket swarm 3 --codex 6.2-sol:high
swarm: codex model '6.2-sol' not found.
       Did you mean --codex gpt-6.2-sol:high?
```

### Stopping a swarm

Use the **Supervisor** tab or the terminal running `--plain`. Keys in a worker tab go to that agent.

| Key | Effect on this swarm |
| --- | --- |
| `Ctrl+C` | Stop dispatch and let assigned workers finish. The supervisor exits and their leases keep renewing. |
| `Ctrl+K` | Stop dispatch, cancel all workers in this swarm and return their unfinished tickets to the shared queue. |

These controls apply to coding and test swarms. A worker crash also returns the assignment. A stopped worker's registered branch, edits and last checkpoint remain available for the next claim. Completed tickets, explicit handoffs and other workers' claims are preserved. Other supervisors can take returned tickets immediately. If shutdown cannot be confirmed, check the worker log and the worktree before resuming.

The supervisor lets assigned workers finish on `SIGINT`, `SIGTERM` or hangup. It reads `Ctrl+K` only from its foreground terminal. Killing the whole process tree with `SIGKILL` can prevent cleanup and leave a lease until it expires.

Workers waiting for a rate limit to reset keep their claims and slots. The swarm renews each original claim during the wait. A plain release can also resume, so its live session still occupies a slot. If a concrete blocker prevents further work, use `release --blocked --note "blocker, attempts, progress and next action"`, publish the record and exit. This is a final handoff. The ticket stays open and the slot becomes available even if Herdr keeps the tab open. The supervisor leaves the blocker for review in this run unless it is waiting on a prerequisite.

On the dashboard, **Running** counts occupied slots. **Waiting** marks a live worker whose ticket is open. **Handed off** and **Finishing** have free slots. The time beside the title is the age of the assignment. In Herdr and Herdr Desktop, a finishing or handed-off tab stays open for follow-ups until it has been idle for 10 minutes. After 30 minutes the supervisor leaves any remaining finishing tab open.

### Keeping the checkout current

The supervisor fetches the launch branch’s configured upstream at startup, before each batch of assignments and when a worker exits. It also checks for local tracking ref changes from workers that publish while their tabs remain open. The dashboard and plain logs show the selected commit and checkout status.

Every worker receives the integration commit in `AGENTICKET_BASE` and a unique suggested path under `~/.worktrees/<project>/` in `AGENTICKET_WORKTREE`. Built-in harnesses get instructions to [create a linked worktree](skill/agenticket/SKILL.md#use-one-git-worktree-per-working-agent-not-per-ticket) there and remove it once it is clean, published and unused. The worker owns cleanup. When a worker registers a fresh worktree, agenticket checks that its branch contains the assigned commit. A handoff keeps its existing branch.

The supervisor fast-forwards the launch checkout under the repository push lock. In the main checkout it also takes the ticket lock and uses a private Git index to preserve published records and newer local log entries, including live leases. Staged changes, conflicting local edits or incompatible ticket histories can leave the checkout behind. Workers can still start from the fetched commit. A local branch ahead of upstream keeps its commits. Divergence or failure to fetch an established upstream pauses assignments and retries after 30 seconds. A finite `--once` run reports a failure. Detached checkouts and branches with no upstream use local HEAD. For offline projects with no tracking ref, the swarm warns if a first fetch fails and uses the local commit.

For manual work, run either command from the integration checkout.

```sh
agenticket sync --json      # Fetch and fast-forward when safe
agenticket sync --base-only # Print the selected commit without changing checkout files
```

The JSON result includes `branch`, `base`, upstream `tip` and `status` or `error`. If Git cannot advance the checkout, `sync` returns nonzero and includes the usable base when available. It never rebases local commits or stashes edits. Independent `push` and `publish` commands still leave checkouts alone.

Inspired by [@kmt-anatolijw](https://github.com/kmt-anatolijw).

## Install

Install the CLI and bundled skill from the repository root with Make, a C99 compiler and Bash.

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

Ticket commands: `add`, `list`, `show`, `deps`, `claim`, `workspace`, `heartbeat`, `release`, `done`, `cancel`, `reopen`, `update`, `comment`, `stats`, `reap`, `init`, `publish`. `agenticket <command> --help` lists the options. Every ticket command takes `--json`, and `add --json` also reads a ticket object from stdin.

Types are free-form. The type `test` is reserved for execution. Other examples include `bug`, `improvement` and `task`. Priorities are `low`, `medium`, `high` and `critical`. `claim --next` takes the highest priority first, then the oldest ticket.

For review findings, `add --by codex --model astra-6.2 --tag durability` records the reporting agent, the model that found the issue and the kind of bug separately. JSON input accepts `"model":"astra-6.2"`. Omit the model if unknown: `show --json` and `list --all --json` return `null` for unattributed tickets. Older binaries discard the model on write; upgrade all writers first.

After checking a finding, use `update <id> --add-tag confirmed` or `--add-tag false-positive`. Leave unchecked findings untagged; a cancellation alone does not mean a false alarm. `agenticket list --all --tag false-positive --json` includes closed tickets and keeps the original model and category tags for comparison.

Every `add` must declare its direct prerequisites. Use `--depends-on ''` for none, `--depends-on tk-aaaaaa` for one, or `--depends-on tk-aaaaaa,tk-bbbbbb` for several. JSON input takes `"depends_on":[]` or an array of existing ticket IDs. `update <id> --depends-on ...` replaces the whole list; `''` clears it. Self-dependencies, cycles and unknown IDs are rejected.

`agenticket deps <id>` shows each direct prerequisite and its current status. Until **all** are `done`, even `claim <id> --force` fails with the blocking IDs and statuses. `list --available` and `claim --next` skip blocked tickets. Cancelled or missing predecessors do not count as done; reopening one blocks future claims again.

Dependencies live in the `depends_on:` header of `.tickets/<id>.md`. Legacy tickets without it have no recorded dependencies; nothing is inferred from prose. Upgrade **all** agents before recording dependencies: older binaries can ignore them on claim and discard the field on write.

`claim` hands out a lease and a token. The lease lasts `--ttl` (default 30m), and `heartbeat` extends it. On a claimed ticket, `heartbeat`, `release`, `done` and `cancel` need the current token. If an agent dies, its lease runs out and the next `claim` can take the ticket. `reap` writes expired leases back to disk.

### Separate coding and test workers

`agenticket swarm 5 --claude --herdr-desktop` takes coding work.
Once a test is ready, `agenticket swarm 2 --test --claude --herdr-desktop`
runs up to two ready test tickets concurrently. Use `--once` to drain
the selected queue and exit. Each worker has its own claim and worktree.

| Worker command | Eligible work |
| --- | --- |
| `agenticket swarm 5` | All types except `test`, including repairs |
| `agenticket swarm 2 --test` | Type `test` without the exact tag `isolated` |
| `agenticket swarm 1 --test --isolated` | Type `test` with the exact tag `isolated` |

Reserve performance measurements and hardware tests with
`agenticket add --type test --tag isolated --depends-on "$id" --title "Measure frame times" --body "$plan"`.
For an existing open test use `agenticket update "$test_id" --add-tag isolated`.
A tag on a bug never changes its worker role. An active claim cannot switch queues.

Start the isolated supervisor on a dedicated, idle machine with the required
devices. The flag selects tickets. It does not reserve CPUs, move work to
another host or confirm hardware availability. Use one worker for exclusive
measurements. The normal priority, dependency and claim rules still apply.

For manual dispatch use `list --available --type test` or
`claim --next --type test` for ordinary tests. Append `--tag isolated` for
dedicated work. Without a type these commands skip all tests.
`list --type test` shows both test queues. Explicit claims still respect
dependencies. Restart old supervisors to pick up routing changes.

For a project where developers write regression tests and leave all execution
to testers, commit `.agenticket-defer-tests` beside the shared `.tickets`
directory. The following example assumes the implementation has been pushed.
Reuse the open smoke ticket on a retry.

```sh
smoke=$(agenticket add --type test --depends-on "$id" --title "Smoke check for $id" \
  --body "On $(git rev-parse HEAD), run ./check.sh reload. Expect the previous value after invalid input.") &&
agenticket done "$id" --token "$token" --test-ticket "$smoke" \
  --implemented '1=load_config rejects missing keys, covered by test_missing_key' \
  --note "$(git rev-parse HEAD) published. Test pending." &&
agenticket publish "$id,$smoke" --push
```

With this marker, a coding ticket requires an open test with a plan and a
direct dependency on it. The CLI checks the link under the claim lock and
records the pending test ID. Completing the coding ticket makes the test
eligible. A test worker builds as needed, executes the checks, and records the
revision, actions and observations. A passing test closes with `done --note`
and any required per-item evidence. No second smoke ticket is needed.
On failure, link a repair bug as an additional prerequisite, preserve the
other dependencies and hand the test back with `release --blocked --note`.
Publish both records. Keep release approval dependent on verification.

Both test queues let healthy checks finish without adding a wall-clock limit.
Workers start long jobs in the background, monitor progress and collect the
original exit status. A poll can expire while the test continues. Preserve
stall detection, operation timeouts and performance checks. Keep incomplete
evidence open and diagnose failures before rerunning a case.

### Require completion reports for one project

Commit a file named `.agenticket-require-completion` beside the shared `.tickets` directory. This enables checks for manual and swarm work, including linked worktrees. Write requirements as top-level lines beginning with `1. `, `2. ` or `3) `. Review all requirements against the implementation and regression code, then record distinct evidence for each number. For an unnumbered ticket use 1 for the whole scope.

```sh
agenticket done "$id" --token "$token" \
  --implemented '1=load_config rejects missing keys, covered by test_missing_key' \
  --implemented '2=reload preserves the running config, covered by test_failed_reload' \
  --note 'abc1234. Reloaded a broken config and observed the old value. Full suite deferred.'
```

Missing evidence, duplicate entries and blank notes leave the claim intact. The CLI checks report coverage. Reviewers still need to verify the evidence. In this mode a release requires `--blocked` and a note. No test deadlines are set by Agenticket.

**Resuming interrupted work:** Claim first, then run `agenticket workspace <id> --token TOKEN` from the linked worktree before editing. This records the branch, not a machine-local path. Use `agenticket comment` when there is a finding, partial fix or test result worth handing over; include the next step. On takeover, `claim` shows the previous owner, reason, branch and last reported note directly (`handoff` in JSON), even after `reap`. No note does not mean no work was done.

Find the branch in `git worktree list --porcelain`, check its actual files, and continue in the same worktree once you know no worker is still writing there. Expiry alone is not proof of that. Registration neither locks the worktree nor backs up uncommitted changes. See the [recovery workflow](skill/agenticket/SKILL.md#use-one-git-worktree-per-working-agent-not-per-ticket).

Many agents can work at once. Every write holds a lock on `.tickets/.lock` and replaces the file atomically, so two `claim --next` calls never return the same ticket.

Agenticket syncs the temporary file before renaming it and the containing directory afterward. If the file sync fails, the target is not replaced. If the rename succeeds but the directory sync fails, the change is already visible: an otherwise successful command still prints its result (including any claim token), warns on stderr and exits with status **3**. Inspect the ticket before retrying; the last change may not survive a power loss.

Tickets stay portable. On save, absolute paths inside the project become relative (`/home/you/app/src/main.c` becomes `src/main.c`), and other paths under your home directory become `~/...`. Without `--by` or `AGENTICKET_AGENT` the author is `agent`, not your login name, and a claim stores a hash instead of the hostname.

`agenticket` looks for `.tickets/` from the current directory up to the Git root, never beyond it. `--dir DIR` or `AGENTICKET_DIR` points it somewhere else.

Linked Git worktrees automatically use the main checkout's `.tickets/`. Claim or finish a ticket in one worktree and `agenticket` sees it immediately in the others, without a merge or an environment variable. Tracked copies in linked worktrees are just snapshots. For a bare repository, linked worktrees share `.tickets/` in the bare repository directory. If you keep Git metadata outside the main checkout with `--separate-git-dir`, use `--dir` to select the same store explicitly.

To share ticket changes, run `agenticket publish <id>[,<id>...] --push` from any checkout of the project. It fetches the upstream of the main checkout's branch (or `--onto origin/main`) and commits on its tip only those tickets' files and their `TICKETS.md` rows; other rows stay as they are upstream. Other agents' unpublished ticket changes stay local, and the main checkout's HEAD, index and files are never touched, even when it is behind. The push is fast-forward only; if the branch moved, `publish` fetches and rebuilds, up to 3 attempts. Without `--push` it prints the commit and the push command. `--author "Name <email>"` sets author and committer. A record already upstream reports `already_published` without a commit. The `--json` result has `ids`, `target`, `tip`, `commit`, `pushed`, `already_published`, `attempts` and `failed_urls`, the push URLs that did not take the commit.

A remote with several push URLs (say Codeberg and GitHub) gets them one after the other, so two agents running `git push` at once can each win a different server and leave them diverged for good. Push with `agenticket push <remote> [<src>:]<branch>` instead (`-C PATH` like `git -C`). It holds one lock per repository, shared by all linked worktrees, for up to `--wait` seconds (default 600). Under the lock it reads every push URL's tip and pushes fast-forward only, never forced. If the commit does not contain the newest tip, it is `behind`: lagging URLs are caught up to that tip, the tracking ref moves there, and you rebase onto `<remote>/<branch>` and push again. If the URLs hold diverged tips, it pushes nothing and names them for repair by hand. The `--json` result has `target`, `commit`, `tip`, `pushed`, `up_to_date`, `behind`, `diverged`, `urls` (each with `before`, `after` and `result`), `failed_urls` and `lock_wait_ms`. `publish --push` uses the same lock and builds on the newest tip across all push URLs. `agenticket push --install-hook [--branch BRANCH]...` adds a `pre-push` hook that refuses plain `git push` of those branches (default `main`).

To keep ticket snapshots out of agent worktrees, use the [worktree setup in the skill](skill/agenticket/SKILL.md#use-one-git-worktree-per-working-agent-not-per-ticket). Git leaves `.tickets/` and `TICKETS.md` out of those working directories without untracking either in the repository.

The [skill installer](install-skills.sh) also accepts `--all`, `--dry-run` and `--uninstall`.

`make test` runs the test suite, including 40 agents claiming tickets in parallel; it needs Bash, Python 3 and Git. `make test-san` runs the same tests under AddressSanitizer and UBSan.

</details>

## License

[MIT](LICENSE)

**Note:** Agenticket coordinates agents working in parallel on one project on one machine. Linked worktrees share a local ticket queue. Pushing tickets to Git shares their history, but does not coordinate live claims across machines.
