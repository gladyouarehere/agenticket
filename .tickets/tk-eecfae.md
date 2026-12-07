---
id: tk-eecfae
type: task
status: open
priority: medium
title: Port capacity-aware dispatch and supervisor signals to C
created_at: 2026-12-07T00:42:53Z
updated_at: 2026-12-07T00:42:53Z
created_by: maintainer
tags: swarm-c
depends_on: tk-db1a8a, tk-b29adc
---

Port Swarm.fill, poll and run to the foreground native supervisor. Claim dependency-ready tickets in priority order, using the existing atomic --max-in-progress behavior across the shared store. Account for other supervisors and manual claims. Refill free slots, wait on an idle queue by default, support --once, and preserve English assignment, capacity, completion and failure messages. Keep failed or interrupted assignments available for handoff review without repeated dispatch in the same run.

Acceptance: race two supervisors against a shared cap, free a slot held by another process, and unblock a dependent ticket. Test SIGINT, SIGTERM and SIGHUP, including a stop between claim and launch. Dispatch exits with the appropriate status, starts no further workers, releases any unlaunched reservation and lets already assigned workers finish. Verify successful and failed finite runs return the expected exit codes.

## Log
- 2026-12-07T00:42:53Z [maintainer] created
