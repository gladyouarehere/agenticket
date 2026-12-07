---
id: tk-eecfae
type: task
status: done
priority: medium
title: Poll the ticket queue and refill free worker slots in agenticket swarm
created_at: 2026-12-07T00:42:53Z
updated_at: 2026-12-07T01:11:42Z
created_by: maintainer
tags: swarm
depends_on: tk-db1a8a, tk-b29adc
---

Implement the foreground scheduling loop inside cmd_swarm in agenticket.c. When run_cli recognizes swarm, this is the command handler it will call. Use a timed wait between queue scans (about two seconds when idle) and rescan promptly when a local worker finishes. Claim dependency-ready tickets in priority order, using the existing atomic --max-in-progress behavior across the shared store. Account for other supervisors and manual claims. Refill free slots, wait on an idle queue by default, support --once, and preserve English assignment, capacity, completion and failure messages. Keep failed or interrupted assignments available for handoff review without repeated dispatch in the same run.

When there are no open tickets and capacity is free, print "No open tickets. Waiting..." once on entry to that state. Report blocked prerequisites or full capacity accurately when relevant. Continue checking without busy-waiting or repeating an unchanged message every poll.

Acceptance: race two supervisors against a shared cap, free a slot held by another process, and unblock a dependent ticket. Test SIGINT, SIGTERM and SIGHUP, including a stop between claim and launch. Dispatch exits with the appropriate status, starts no further workers, releases any unlaunched reservation and lets already assigned workers finish. Verify successful and failed finite runs return the expected exit codes.

## Log
- 2026-12-07T00:42:53Z [maintainer] created
- 2026-12-07T00:49:11Z [maintainer] updated
- 2026-12-07T01:11:42Z [maintainer] done: Implemented in 064789c. Tested capacity, competing supervisors, delayed tickets, signals and dependent work under the normal and sanitized builds.
