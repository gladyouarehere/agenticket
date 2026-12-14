# Repository instructions

## Publish work on topic branches

Before editing code, documentation or tickets, switch to the topic branch for that work. If the work starts on `main`, create a topic branch first. Group related tickets, tests and README updates on the same branch. Use `feature/swarm` for tickets tagged `swarm`. Implement the built-in `agenticket swarm` command in `agenticket.c` alongside the other subcommands.

Start a swarm from the intended topic branch. When working on this repository, each worker prepares its own linked worktree and integrates completed changes on that topic branch. Commit the ticket records and generated `TICKETS.md` on the same topic branch.

Before closing a ticket, run the smallest relevant smoke check yourself and record the actual result on that ticket. Aim for seconds and keep it under two minutes where practical. Run full suites, benchmarks, hardware checks or isolated runs only on explicit request. Push to the matching remote topic branch. On the first push, set its upstream. Verify the destination before each push, including when a local worker branch already tracks `origin/main`. When the topic is ready, push it directly to remote `main` as a fast-forward with `agenticket push origin HEAD:main`, which locks both push URLs; no pull request is needed.

Review the diff and stage only the intended changes. Do not include unrelated work or force-push. If checks, the commit, or the push fail, report what failed and what remains uncommitted or unpushed.

## Refresh an existing installation after pushing

After a successful push of this repository, if `agenticket` is already on `PATH`, rebuild and install the binary and install the bundled skill before reporting completion:

```sh
if bin=$(command -v agenticket); then
    make -B install-all BINDIR="$(dirname "$bin")"
fi
```

Skip both installs if the binary is absent. If the refresh fails, report the installation error separately from the successful push.
