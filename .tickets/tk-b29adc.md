---
id: tk-b29adc
type: task
status: done
priority: medium
title: Run each assigned ticket as an independent native worker
created_at: 2026-12-07T00:42:53Z
updated_at: 2026-12-07T01:11:42Z
created_by: maintainer
tags: swarm
depends_on: tk-ba938b, tk-b0f480
---

Implement this part of the built-in agenticket swarm command in agenticket.c. Port Swarm.launch, work_ticket and process-group cleanup to C. After a successful claim, create and register a dedicated linked worktree with the existing sparse exclusions. Build the English prompt from the ticket, handoff and optional note. Run the harness in that worktree, capture its output in a private run directory, renew the lease and invoke native completion handling. The single-ticket process must finish independently after the dispatcher exits. Preserve the persistent log and publish its completion marker.

Acceptance: verify the worktree is registered before edits and two workers use distinct directories. Exercise loss of the lease, harness startup failure, nonzero exit, missing report and partial setup. Stop and reap the assigned subprocesses on failure, release only a still-owned claim, and preserve partial edits for handoff. A failed assignment must never take a second ticket.

## Log
- 2026-12-07T00:42:53Z [maintainer] created
- 2026-12-07T00:49:11Z [maintainer] updated
- 2026-12-07T01:11:42Z [maintainer] done: Implemented in 064789c. Verified isolated assignments, worker failures and detached completion with two live workers.
