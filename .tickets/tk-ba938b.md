---
id: tk-ba938b
type: task
status: done
priority: medium
title: Set up the built-in swarm command in agenticket.c
created_at: 2026-12-07T00:42:52Z
updated_at: 2026-12-07T01:11:42Z
created_by: maintainer
tags: swarm
depends_on:
---

Implement repository and store setup for the built-in swarm subcommand directly in agenticket.c. Reuse its ticket discovery, lease tokens, lock-protected mutations, dependency checks and claim capacity limit. Preserve existing ticket formats and the current public command while the port is assembled. Share only the process and Git helpers the implementation needs, including argv execution, working directory selection, output capture and status handling.

Acceptance: build with the repository's strict flags and no new library or interpreter. Exercise repository/store discovery from a subdirectory and a linked worktree, relative --dir and AGENTICKET_DIR, missing executables, and Git paths with spaces. Reject a mismatched store or a detached/unborn starting HEAD before claiming. Distinguish capacity reached, ordinary errors and a visible mutation with durability warning (exit 3).

## Log
- 2026-12-07T00:42:52Z [maintainer] created
- 2026-12-07T00:49:11Z [maintainer] updated
- 2026-12-07T00:56:29Z [maintainer] claimed (ttl=2h)
- 2026-12-07T01:11:42Z [maintainer] done: Implemented in 064789c. Verified shared store discovery from a nested linked checkout, store mismatch handling and strict C99 compilation.
