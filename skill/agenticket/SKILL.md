---
name: agenticket
description: Manage local, git-friendly tickets with the agenticket CLI. Use this skill to plan, group, file, inspect, claim, implement, delegate or close tickets, including batches, out-of-scope bugs and concrete follow-ups. For ticket implementation in Git, claim first, then enter a dedicated linked worktree before any build, test or edit, including baseline checks. Also use this skill before pushing to branches shared by multiple agents, including main. Push them with `agenticket push`.
---

# agenticket

`agenticket` is a local, zero-daemon, git-friendly CLI for managing project tickets stored as one Markdown file per ticket in `.tickets/<id>.md`. It discovers `.tickets/` by walking upward to the nearest Git root without crossing it. The first `add` creates the store at the Git root if needed.

## Running a swarm

The swarm supervisor is built into the C99 CLI. It uses Git and the selected harness executables. When asked to keep N workers processing tickets, run `agenticket swarm N` from the intended Git branch. Select built-in harnesses with `--codex` (default), `--omp`, `--pi`, `--claude` or `--antigravity` (alias `--agy`). Each accepts an optional `MODEL[:LEVEL]` and can be repeated. For example, `agenticket swarm 5 --codex gpt-6.2-sol:high --omp --claude sonnet` mixes three selections. The supervisor shuffles each cycle and waits for new tickets when idle. Use `--once` for a finite run or `--worker /path/to/launcher[:MODEL]` for a custom launcher.

Use `agenticket swarm N --test` for ordinary test tickets and `agenticket swarm 1 --test --isolated` on a dedicated runner for tests marked `--type test --tag isolated`. Mark measurements and hardware checks that require a dedicated environment at creation. The flag selects a queue only. Confirm machine availability and required devices before measuring. Never launch isolated work on a shared worker host.

Normal swarms, `claim --next` and `list --available` skip all test tickets. For manual dispatch add `--type test` for ordinary checks or `--type test --tag isolated` for dedicated checks. Only exact type `test` enters either test queue. Keep implementation, writing regressions and repairs on normal tickets, even when they concern performance.

Launching a swarm requires one ready ticket in the selected queue. When nothing can start, the command exits with status 1 before opening a supervisor or contacting a model. Inspect the local queue with `agenticket swarm --explain`, `agenticket swarm --explain --test` or `agenticket swarm --explain --test --isolated`. These commands never fetch or claim work. Follow each arrow from a blocked ticket to its prerequisite. Check the owner, queue, handoff and any missing or cancelled prerequisites. Use `agenticket show ID` for the history. Preserve genuine dependencies. A running supervisor shows new blockers and waits for work to become available unless launched with `--once`.

**When the project has `.agenticket-defer-tests` beside its shared store**, coding workers implement every requirement, author the regressions, review and publish. Defer all test execution, including smoke checks, even when older tickets request a run. Create or reuse an open ticket with `--type test --depends-on "$id"` and give the revision, setup, exact check and expected observations in its body. Complete the coding ticket with `done "$id" --test-ticket "$smoke"`, applicable evidence flags and a note stating that verification is pending. Publish both with `agenticket publish "$id,$smoke" --push`. This replaces the development smoke instructions below.

**Test workers** run only the assigned verification and record real evidence. No product or test code edits. Close a successful test with a note covering the revision, checks and observations and any required per-item evidence. No recursive smoke ticket. On failure create or reuse a bug, add it to the test's dependencies without losing existing prerequisites, record the failure and hand off via `release --blocked --note`. Publish both records. Leave missing evidence open.

Let healthy tests finish regardless of elapsed time. Start long checks as background jobs without a shell `timeout` or tool deadline. Keep the job ID and log, check progress periodically and collect the test's own exit status. If a poll expires, keep watching the original job. Preserve the runner's stall detection, operation timeouts and performance assertions. On a suspected hang, inspect the last checkpoint and child activity. Record a confirmed stall or interruption as incomplete. Reuse valid passes and never retry an unchanged failure.

Each supervisor runs up to N workers of its own. Supervisors share the ticket queue and claim tickets atomically. Use a trusted checkout. Built-in workers run unattended with full access by default. Decide routine questions yourself and default to yes for setup relevant to the ticket. `--no-full-access` keeps the harness's configured approval policy. Custom launchers manage their own permissions.

Interactive launches open Herdr by default. Use `--herdr-desktop` for the desktop app, `--tmux` for tmux or `--plain` for the current terminal. Claude tabs keep workspace trust and startup settings private. They share the launch profile's credential store and refresh lock through `CLAUDE_SECURESTORAGE_CONFIG_DIR`. If Claude asks for a fresh login, sign in once in the same profile and retry interrupted requests only for still-assigned work. Full-access Claude workers skip the bypass warning and approve project MCP servers. The tabs enable supported language servers already on PATH for the session. Codex and Antigravity receive session-scoped workspace trust. Each worker tab runs the native harness and accepts follow-up input.

The supervisor fetches the launch branch's upstream before each dispatch batch. It fast-forwards that checkout when safe and shows the result on the dashboard. Each worker gets the selected commit in `AGENTICKET_BASE`, even when local changes hold the checkout back. A fetch failure with a known upstream or diverged history pauses new assignments. Never reset, stash or clean the launch checkout to get past a warning.

In the **Supervisor** tab or `--plain` terminal, use `Ctrl-C` to stop new assignments and let current workers finish. Use `Ctrl-K` to cancel all workers in this swarm and return their unfinished tickets. Keys in a worker tab go to the harness. A crash or interruption preserves the registered branch and last checkpoint. Check the handoff and existing worktree before resuming. If the supervisor reports unconfirmed shutdown, verify that the worker and its tools have stopped before reusing the checkout.

The worker receives a normal claim, its token in `AGENTICKET_CLAIM_TOKEN`, and the CLI path in `AGENTICKET_CLI`. Follow the target project's instructions for testing, Git, and ticket completion as you would after a manual claim.

Keep your claim during an automatic rate-limit wait. The swarm renews the original lease. A live worker with an ordinary release appears as `Waiting` and still holds a slot. An explicit `release --blocked` is final. It frees the slot and shows `Handed off` even while the interactive session stays open for publication and idle cleanup. Never resume that assignment.

In Herdr and Herdr Desktop the supervisor shows a closed ticket's remaining tab as `Finishing` while it waits for 10 continuous minutes of idle time. It checks upstream publication and can remind the worker once before closing the session and its background processes. If the tab has not qualified after 30 minutes, it stays open. tmux sessions stay open for follow-ups.

A closed ticket's record must reach the upstream branch: run `agenticket publish <id> --push`, with `--author` if the project requires a Git identity. Workers start in the launch checkout with `Work on ticket <id>.` as the first line. The ticket is already claimed. Read it with `agenticket show <id> --json` and follow the project’s workspace and handoff instructions.

## Every open ticket is actionable work

- **`.tickets/` holds concrete work meant to be implemented (`bug`, `improvement`, `task`), not unworkable wishlists.** Rough or unscheduled ideas belong in the project's design document (`DESIGN.md` or roadmap) — do **not** file open `--type idea` tickets that workers are forbidden to claim. Only create a ticket once it is concrete, self-contained work that an implementing agent can pick up and finish.
- **Any available open ticket in your assigned queue may be claimed.** Respect `depends_on` (never bypass unfinished prerequisites) and any explicit `--type` or `--tag` filter the user asks for. Never invent extra tag or type filters (such as a retired release tag) that hide ready open tickets and leave workers idle.
- **Only wait when nothing in your queue is truly available** (every remaining open ticket is claimed by another worker or blocked by `depends_on`). Never enter a polling loop on an empty tag filter while open tickets sit unclaimed.

## Use one Git worktree per working agent, not per ticket

**Claim before creating a branch or worktree.** Inspect and claim tickets from the current checkout. An entry in `list --available` can be claimed by another worker before you act. Prepare the implementation worktree only after `agenticket claim` returns the assigned ticket and its claim token. While waiting for eligible work or after losing a claim race, stay in the current checkout.

**Read `handoff` in the successful claim before choosing a worktree.** `null` means there is no handoff. Otherwise read the reason, previous owner and last reported note. A missing note means *no checkpoint recorded*, not *no work done*.

- If `handoff.branch` is set, find the `branch refs/heads/<branch>` entry in `git worktree list --porcelain` in this clone. Use the `worktree` path from that entry, not a path guessed from the branch name. Inspect `git -C "$path" status --short --branch`, staged and unstaged diffs, and untracked files without changing them.
- Resume **in that existing worktree** only after confirming the old worker and any build/edit subprocesses have stopped and no other worker uses it for another ticket. An expired TTL or forced claim does not establish that. If ownership is uncertain, coordinate first; do not write there, reset, clean, or force a second checkout of the branch.
- No matching worktree? Look for the recorded branch and inspect its commits. If the old worktree was removed, only committed changes can be recovered from the branch. If no branch was registered, consult the log and available worktrees; do not assume an unrelated dirty tree is yours. If the work cannot be located safely, report what is missing rather than silently starting over.

**You MUST work in a dedicated linked Git worktree before editing project files, building, or running tests (including baseline tests).** Reuse the worktree assigned to your session or create one from the intended base commit. If you cannot create or enter it, stop and report the blocker; do not fall back to the main checkout. For a fresh worktree, use the swarm's pinned commit. For a manual assignment, run `agenticket sync --base-only` from the intended integration branch to fetch and select the base without changing its checkout. If the command fails, diagnose the upstream problem before proceeding. Keep worker worktrees and logs out of the home directory’s top level. Use `AGENTICKET_WORKTREE` for fresh swarm work or a unique path under `~/.worktrees/<project>/` for manual work. Keep a project’s own isolation layout when required. Example from the launch branch, with `worker-a` replaced by a unique session name:

```sh
base=${AGENTICKET_BASE:-$(agenticket sync --base-only)} &&
  project=$(basename "$(git rev-parse --show-toplevel)") &&
  tree=${AGENTICKET_WORKTREE:-"$HOME/.worktrees/$project/worker-a"} &&
  mkdir -p "$(dirname "$tree")" &&
  git worktree add --no-checkout -b agent/worker-a "$tree" "$base" &&
  cd "$tree" &&
  git sparse-checkout set --no-cone '/*' '!/.tickets/' '!/TICKETS.md' &&
  git read-tree -mu HEAD &&
  git merge-base --is-ancestor "$base" HEAD
```

This checks out the project without local copies of the ticket store or overview. For an existing clean, full **linked** worktree, run only the `git sparse-checkout set` command inside it. Do not replace custom sparse rules, discard local ticket changes or apply these exclusions to the main checkout.

If a harness created a worktree automatically, check the selected commit with `git merge-base --is-ancestor "$base" HEAD` there too. A fresh swarm registration rejects a branch missing its assigned base. Fast-forward a clean, newly created branch with `git merge --ff-only "$base"` if necessary. For an existing handoff, inspect its work and integrate the base on the worker branch while preserving prior changes.

Before the first edit, build, or test, run `git rev-parse --show-toplevel` and confirm the path is your assigned worktree. To check that it is linked, run `git rev-parse --absolute-git-dir` and `git rev-parse --path-format=absolute --git-common-dir` and verify that the two paths differ. **Register it from inside that worktree** with `agenticket workspace <id> --token <claim_token> --json`. Do this for each ticket you implement, even when reusing an existing worktree. Registration records its branch; it does not save files or lock Git. Ticket administration alone does not require a worktree.

For delegated work, the coordinator must first secure the claim for the worker. Only then assign the worker its own linked worktree and start it there (or use the agent runner's worktree isolation). Have each worker verify its working directory before starting. Never send parallel workers into the main checkout or the same worktree, even if they own different files.

In Claude Code, after claiming, move the coordinator into its worktree with `EnterWorktree`, or reuse a verified worktree already assigned to the session. If the tool is unavailable, create the worktree with Git and give absolute paths in every file and shell tool call; a shell `cd` does not always carry over to the next call. Claude Code branches new worktrees from the remote's default branch unless the `worktree.baseRef` setting is `"head"`, so check the base before starting. While the session is in that worktree, Claude Code refuses git commands aimed at the main checkout: after `EnterWorktree`, leave with `ExitWorktree` (`keep`) before integrating there. In a session started with `claude --worktree`, publish ticket records with `agenticket publish` and report the code integration as remaining work for the main checkout.

For a fresh delegated assignment, set `isolation: "worktree"` on the Agent tool call or use a custom subagent with `isolation: worktree` in its frontmatter. Send the ticket ID, claim token, expected base and the instructions to verify and register the worktree before any edit, build or test. If the worker cannot verify isolation, have it stop. To resume a handoff, start a separate worker session in the existing verified worktree. If an isolated worker cannot be started, implement in your own verified worktree.

You may claim several tickets you intend to work on together. Each needs its own claim token and lease: keep each lease current and finish or release each ticket separately. Leave unrelated future work available for other agents.

Use `agenticket` to read and update tickets even though `.tickets/` is absent here. Linked worktrees share the main checkout's `.tickets/` and claim lock; no environment variable or merge is needed. After `done`, or any ticket change others need, run `agenticket publish <id> --push --json`, passing the project's required Git identity with `--author "Name <email>"`. It commits only those tickets' files and `TICKETS.md` rows onto the fetched upstream branch, so other agents' uncommitted ticket changes or a main checkout behind its upstream do not matter. Do not commit ticket files from the main checkout. The supervisor also checks for publication after dispatch. For manual work, where project instructions allow, run `agenticket sync --json` in the integration checkout after publishing. If that reports a conflict, leave the local files in place and report the reason.

**Clean up your worker worktree after publication.** When creating a private worker branch, set its upstream to the intended publication branch if known. Pushing `HEAD:main` alone does not set an upstream. If none was set and the worker committed directly to the shared branch, confirm the destination and fetch it. For example, after a verified push to `origin/main`, run `git fetch origin main`, confirm `git merge-base --is-ancestor HEAD origin/main` in the worker tree, then `git branch --set-upstream-to=origin/main`. Never repoint an existing upstream to pass a cleanup check.

Once no other ticket, process or worker needs it, leave the worktree and remove it and its **private worker branch** from the main checkout. Keep shared integration branches. Check ignored files for anything valuable before removal.

```sh
git -C <worktree> status --porcelain     # must be empty: nothing uncommitted or untracked
git -C <worktree> log @{upstream}..HEAD  # must be empty: nothing unpushed
git -C <worktree> merge-base --is-ancestor HEAD @{upstream}  # must succeed
git worktree remove <worktree>
git branch -d <branch>
```

A branch without an upstream counts as not pushed. If either check fails, keep the worktree: uncommitted or unpushed work would be lost. Never pass `--force`. Leave a branch in place when `git branch -d` refuses it.

Always prefer `--json` when reading or mutating tickets programmatically so output is structured and unambiguous.

## Push shared branches with `agenticket push`

Push every branch that other agents also push to, such as `main`, with `agenticket push`, never with plain `git push`. This applies in every project, with one push URL or several, with or without a guard hook:

```sh
agenticket push origin HEAD:main --json
```

A remote with several push URLs (for example Codeberg and GitHub) receives a plain `git push` one URL after the other. When two agents push at the same moment, each can win a different server, and the servers stay diverged. `agenticket push` holds one lock per repository, shared by all its linked worktrees, while it reads the branch on every push URL and pushes. It only fast-forwards and never forces. Act on its result:

- `ok: true`: every push URL holds your commit.
- `behind: true`: the branch moved and nothing of yours was pushed. `origin/main` now points to the newest tip. Rebase or merge onto it, run the checks the project requires, and push again.
- `diverged: true`: the push URLs hold different histories, and nothing was pushed. Stop and report it. Do not force-push or repair it unless the user asks.
- `failed_urls` with `unreachable` or `rejected` results: your commit reached the other URLs. Report the failed ones; the next `agenticket push` brings a lagging URL up to date.

`agenticket publish <id> --push` takes the same lock, so ticket records and code pushes cannot race. A topic branch that only you push to may still be pushed with `git push`. `agenticket push --install-hook` adds a pre-push hook that rejects plain `git push` to `main` (`--branch` names others); without the hook, following this rule is what keeps the servers in sync.

## Standard Categories & Priorities

- `--type`: `task`, `bug`, `improvement` (use concrete actionable types; avoid filing unworkable `--type idea` tickets — put rough ideas in the project's design doc instead)
- `--priority`: `critical`, `high`, `medium` (default), `low`
- Statuses: `open`, `in_progress`, `done`, `cancelled`

## Common Workflows

### 1. Inspect open work at session start
```bash
agenticket stats --json
agenticket list --available --json
agenticket list --available --type bug --json
agenticket list --available --type task --json
agenticket show <id> --json
agenticket deps <id> --json
```
`list`, `show` and `deps` are read-only. An expired or dead-PID lease makes the ticket effectively `open`, but it is `available` only when every direct prerequisite is `done`.

### 2. Create tickets (bugs, improvements, tasks)
**Plan the batch before the first `add`.** Each swarm ticket starts a fresh worker. Aim for one result a worker can implement, verify and land in one focused session. Before splitting, ask what another worker gains from the handoff.

- **Group** steps when a fresh worker would repeat the investigation or recreate an expensive test setup. If A exists only for B, usually keep them together. The same applies to several symptoms of one bug or the same change across callers. Include relevant tests and docs.
- **Split** where a tested result unlocks parallel work or lets a ready part ship while another is blocked. If the combined work would outgrow one session, split at a verifiable milestone. Keep unrelated fixes separate even if they touch the same file.

**Finish the instructions before `add`.** A swarm can claim the ticket immediately. Assume the worker gets only the ID, the repository and its instructions. Carry decisions from the conversation into the body. A small bug may take just a failing example, the expected result, the location and a regression check.

For work that crosses components or leaves room for conflicting implementations, do the following while writing the ticket.

1. **Trace one real case.** Inspect the intended integration base. Follow the input through the code that changes state to the user-visible result. Name the relevant repo-relative paths, symbols and existing tests. Say where today's behavior diverges. Label hypotheses and proposed new interfaces clearly.
2. **Check the prerequisites.** Verify that each component can receive and use the required data on that base. A closed ticket or a prototype on another branch is insufficient evidence. Include missing work in the ordered steps or, if shared, give it one prerequisite ticket with its own acceptance test. Name the interface each consumer should find and how to check it.
3. **Write a numbered implementation plan.** For each step, name the file or component that owns the change, the action to take and a check with the expected result before moving on. Resolve decisions that affect other steps or workers up front, including data shapes, ordering, failure behavior and state to preserve. Spell out what must stay unchanged. Distinguish requirements from suggestions and leave routine local choices to the worker.
4. **Show how to prove it.** Give the focused command and setup or an exact manual procedure, with expected results. Include a realistic failure or boundary case. If the check is missing, specify the test to add and what would fail before the fix. For integration work include the actual entry point and the evidence that distinguishes a working feature from a passing component test.

**Review as a fresh worker.** What plausible wrong implementation would still pass? Add the smallest check that catches it. If a key assumption could be false, give the worker a first check and a fallback. For example, if the shared reader is missing, verify the integration revision and report the gap before writing a second parser. Never invent paths, commands or results to fill a template.

**Declare dependencies on every `add`.** Create prerequisites first. In `--depends-on` (JSON `depends_on`), list all other tickets required by any step in the group. Use `''` (JSON `[]`) for none. In this example project, the editor and indexer currently parse the same file independently. Both can proceed in parallel once the shared reader lands.

```bash
format=$(agenticket add --title "Share project validation between editor and indexer" --depends-on '' \
  --body 'The editor accepts v2 files that the indexer rejects. Both should support only v1. Leave caller changes to the consumers.
1. In tests/test_project.py add fixtures for v1, malformed JSON and v2. Reproduce the disagreement on the same v2 file with both existing readers.
2. In project.py add read_project(path). Run python3 -m unittest tests.test_project and verify v1 returns the original fields and v2 raises ProjectError with the path.
3. In read_project translate malformed JSON into the same error. Rerun the suite and assert the error path and unchanged file bytes for both failures.') || exit 1
agenticket add --title "Keep the current project open on validation failure" --depends-on "$format" \
  --body 'In editor.py open_project, call project.read_project before replacing the current model. Display the ProjectError path on failure. Extend tests/test_editor.py and run python3 -m unittest tests.test_editor. Open A, edit it, then open an unsupported version B. A must retain the edit. A valid B must still open.'
agenticket add --title "Skip invalid projects during indexing" --depends-on "$format" \
  --body 'In indexer.py scan, use project.read_project for each file. Catch ProjectError per file and report its path once. Extend tests/test_indexer.py and run python3 -m unittest tests.test_indexer. Scan valid A, malformed B, valid C in order. Only A and C should be searchable.'
```

Use `update <id> --depends-on ID[,ID...]` to replace the entire list on an existing ticket (`''` clears it). Dependencies mentioned only in a design document or ticket body are **not** enforced.

When filing a finding, pass the exact ID of the model that found it with `--model` (JSON: `model`). Keep `--by` for the agent or harness. If the finder model is unknown, omit it rather than guessing. Tag the kind of issue (e.g. `concurrency` or `durability`). After verification, use `update <id> --add-tag confirmed` or `--add-tag false-positive`; if correcting a prior verdict, remove its tag with `--rm-tag` in the same update.

```bash
agenticket add \
  --depends-on '' \
  --type bug \
  --priority high \
  --title "Reject an empty key without crashing" \
  --body 'In src/parser.c parse_key, reject =value with ERR_EMPTY_KEY before reading the first key byte. Add both =value and a=value to tests/parser.c. Run make test and verify the first returns the error without crashing and the second still parses.' \
  --tag parser,crash \
  --by "${AGENTICKET_AGENT:-agent}" \
  --json
```
Or pipe structured JSON on stdin:
```bash
printf '%s\n' '{"type":"task","priority":"medium","title":"Restore focus after closing search","body":"In editor.py close_search, return focus to the active editor. Open search, press Escape, then type x. Verify x appears once in the editor and search stays closed.","tags":["ux"],"depends_on":[]}' \
  | agenticket add --json
```

### 3. Claim a ticket with a realistic TTL lease
Pick the highest-priority oldest available ticket atomically (safe under heavy concurrency):
```bash
agenticket claim --next --by <agent-id> --ttl 30m --json
```
Optionally filter by `--type` or `--tag` only when focusing on a requested area (e.g. `--type bug`):
```bash
agenticket claim --next --type bug --by <agent-id> --ttl 30m --json
```
Or claim a specific ticket:
```bash
agenticket claim <id> --by <agent-id> --ttl 1h --json
```
- If a claim is blocked, the error names the unfinished predecessors and their statuses. Use `deps <id> --json` to inspect them, or `claim --next` to take other ready work. Do not start blocked work, clear its dependencies, or override another agent's claim to get around the block.
- **Wait in the current checkout only when nothing is available.** If `agenticket list --available --json` returns no eligible tickets (all open tickets are currently claimed or blocked by `depends_on`), recheck periodically (for example, once a minute) without creating a branch or worktree, and resume with a normal claim when work unblocks. Never wait on a stale or retired tag filter while open tickets exist.
- **Choose `--ttl` honestly** based on expected effort (`15m`, `30m`, `1h`, `2h`).
- **Save `claim_token`** from the JSON output. `workspace`, `heartbeat`, `release`, `done` and `cancel` require the current token on a claimed ticket. If you lose the lease, stop editing immediately; do not assume the worktree is still yours.
- **Do not pass `--pid $$`** when each command runs in a fresh shell, as in Claude Code and most other agent harnesses: that shell exits right away, the claim counts as dead, and your next `heartbeat` or `done` fails with "claim has expired". Only pass `--pid` with the PID of a process that lives as long as the task, such as a worker script's own PID; otherwise rely on `--ttl`.

### 4. Extend lease, log progress, release, or finish
- **Need more time?** Extend the lease before it expires:
  ```bash
  agenticket heartbeat <id> --by <agent-id> --token <claim_token> --ttl 45m --json
  ```
- **Leave a checkpoint when something becomes worth recovering**, not just before release. Record the finding or change, evidence (file, commit or test result), and the next concrete step. Distinguish tests that passed from tests not yet run. Write it now: a killed session cannot leave a final note. No progress change? Just heartbeat.
  ```bash
  agenticket comment <id> "Empty input reproduced. Uncommitted fix in src/foo.c; regression test not run. Next: run tests/empty.sh." --by <agent-id> --json
  ```
- **Finish the whole ticket.** Implement every requirement and its regression coverage. Review each numbered item against the changed code. A smoke check limits the test execution only. Keep working through fixable problems, including timeouts and setup. Do not reduce scope to fit a session, split off unfinished requirements to close early or report a partial implementation as done.
- **Blocked?** Only hand off when a specific blocker prevents further progress. Link real prerequisites, preserve work, describe the blocker and attempts and identify the next action. Publish the release and exit. Keep the claim during automatic rate-limit waits.
  ```bash
  agenticket release <id> --by <agent-id> --token <claim_token> \
    --blocked --note "Device absent after reconnect. Parser committed in abc1234. Resume on the test seat." --json
  ```
- **Completed?** With `.agenticket-require-completion` beside the shared ticket store, `done` requires one distinct `--implemented 'N=code and regression evidence'` per top-level numbered requirement (`1. ` or `1) `). Use 1 for the entire scope if unnumbered. Include the revision, smoke action, observed result and deferred runs in `--note`. A rejected report keeps the claim. Complete missing work before retrying. Other projects may omit the evidence flags.
  ```bash
  agenticket done <id> --by <agent-id> --token <claim_token> \
    --implemented "1=parser rejects empty input, covered by test_empty" \
    --implemented "2=UI preserves the previous result, covered by test_reject" \
    --note "abc1234. Empty input showed the error and preserved prior output. Full suite deferred." --json
  ```

#### Hand off a merge conflict that needs a decision

Commit your tested ticket changes on your own branch before merging the current `main` into it. If both changes can be preserved, resolve the conflict there, test the combined behavior and integrate normally. If the requirements contradict each other or the intended behavior is unclear, stop rather than guessing:

1. Leave `main` untouched by the unresolved merge. Keep the branch and its worktree, including the conflicted index and any uncommitted resolution work. Do not reset, abort, commit conflict markers, or remove or reuse that worktree.
2. Create one `--type task --priority critical --tag merge-conflict` ticket (reuse the existing one for this conflict). In its title name the blocked ticket ID. In its body record the branch, both commit IDs, conflicted repo-relative paths, what each side requires, why the evidence does not settle it, and the precise decision needed. Give the next agent a starting point: locate the preserved branch with `git worktree list`, inspect `git status` there, and name the tests to run once a decision is made.
3. Use `deps <original-id> --json` and `update <original-id> --depends-on ...` to add the decision ticket **without dropping existing prerequisites**. Release the original claim with its token and `--blocked --note "Blocked by <conflict-ticket-id>. Resume on <branch>."` Leave the ticket open. Notify the user of the critical ticket and the question. Do not loop on `claim --next` or file another escalation for the same decision.
4. Once the decision is recorded, close the decision ticket. Reclaim the original when ready, finish the merge in the preserved worktree, test the combined result and close the original after integration.

### 5. Clean up expired leases on disk (optional, e.g. before committing)
```bash
agenticket reap --dry-run --json
agenticket reap --json
```

## Guidelines for Agents

1. **Always check if `agenticket` is installed** (`command -v agenticket`). If `.tickets/` does not exist yet and the user asks to create a ticket, `agenticket add` creates `.tickets/` automatically at the git root (or current directory).
2. **Never edit `.tickets/*.md` manually.** Use the `agenticket` CLI for every ticket change.
3. **Never silently abandon a claimed ticket.** For a genuine blocker use `agenticket release --blocked` with a note explaining what you tried, the obstacle and how to resume.
4. **Keep ticket bodies self-contained** (file paths, reproduction commands, acceptance criteria) so a brand-new agent with zero prior context can solve the ticket immediately.
5. **Write paths relative to the project root** (`src/foo.c`, `tests/run.sh`), never `/home/<user>/project/src/foo.c`. Tickets are committed: a teammate's agent must be able to open the path on another machine, and an absolute path leaks your username and directory layout. On save, the CLI makes absolute paths under the project root relative and turns `$HOME/...` into `~/...`. It cannot catch every form (symlinked paths, other users' homes), so write paths relative yourself.
6. **Keep machine-local details out of tickets.** Leave out usernames, hostnames and references to files outside the repository (scratch or temp files, local config). Use a role for `--by` (`claude`, `codex`), not a person's name.
