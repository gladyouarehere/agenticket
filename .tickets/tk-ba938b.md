---
id: tk-ba938b
type: task
status: open
priority: medium
title: Build the native swarm core and reuse the C ticket store
created_at: 2026-12-07T00:42:52Z
updated_at: 2026-12-07T00:42:52Z
created_by: maintainer
tags: swarm-c
depends_on:
---

Add the C99 sources and Makefile wiring needed to link swarm code into agenticket and its sanitizer build. Establish the internal interfaces used by dispatch, assignments, integration and terminal launch. Reuse agenticket.c's ticket discovery, lease tokens, lock-protected mutations, dependency checks and claim capacity limit. Preserve existing ticket formats and the current public command while the port is assembled. Share only the process and Git helpers the implementation needs, including argv execution, working directory selection, output capture and status handling.

Acceptance: build with the repository's strict flags and no new library or interpreter. Exercise repository/store discovery from a subdirectory and a linked worktree, relative --dir and AGENTICKET_DIR, missing executables, and Git paths with spaces. Reject a mismatched store or a detached/unborn starting HEAD before claiming. Distinguish capacity reached, ordinary errors and a visible mutation with durability warning (exit 3).

## Log
- 2026-12-07T00:42:52Z [maintainer] created
