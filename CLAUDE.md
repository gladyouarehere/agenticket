@AGENTS.md

## Tickets

For any request to take, implement or delegate tickets, invoke the `agenticket` skill before building, testing, editing or delegating. If the skill is unavailable, read `skill/agenticket/SKILL.md` first.

Claim first. Then, before any build, test or edit, including baseline checks, move into a dedicated linked worktree: use `EnterWorktree`, or reuse a worktree already assigned to you. Verify it with `git rev-parse --absolute-git-dir` and `git rev-parse --path-format=absolute --git-common-dir` (the paths must differ) and register it for each ticket with `agenticket workspace <id> --token <token>`. Never build, test or edit in the main checkout.

When delegating with the Agent tool, set `isolation: "worktree"` on every worker. Give each worker its ticket ID and claim token, and have it verify and register its own worktree before any build, test or edit. If isolation is unavailable, implement in your own verified worktree instead.
