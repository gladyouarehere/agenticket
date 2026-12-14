---
id: tk-8f5abc
type: bug
status: done
priority: high
title: Explain why swarm workers are idle and identify the blockers in each queue
created_at: 2026-12-14T21:08:21Z
updated_at: 2026-12-14T21:25:52Z
created_by: codex
tags: swarm
depends_on:
---

A supervisor with free slots shows only Blocked for every ordinary test when its prerequisites are pending in other queues. The plain output has no IDs and --once exits without giving the reason.
1. In agenticket.c use the same ticket snapshot, effective leases and queue selection as sw_scan to show which work is ready, blocked, held or needs review. Show the blocking tickets, their titles, queues, status and owners or unclaimed state. Identify cross-queue work without sending ordinary workers to dedicated tests or coding.
2. Make reasons readable on the interactive dashboard and in --plain including --once. Refresh on meaningful changes without repeating unchanged output. Expose a read-only way to see the full reasons without starting a worker or disturbing another supervisor. Preserve controls, terminal clipping and assignment safety.
3. Add focused offline regression coverage for blocked test workers, multiple dependencies, held and unclaimed work, queue separation, safe rendering and recovery when work becomes available. Document diagnosis in README.md and the skill. Build with make agenticket. Use the fixture in tests/test_swarm.py and the queue checks in tests/test_verification.py for verification.
4. Per the operator, if the selected queue cannot start even one worker, refuse the initial launch with a nonzero error before opening terminal sessions or claiming tickets. Identify common or multiple prerequisite tickets and which work they hold up. Apply this to coding, ordinary and isolated queues after startup sync. Distinguish an empty selection and existing claims. After work has started, keep the supervisor alive when remaining tickets become blocked, show why and resume eligible work. Keep --once finite. Cover both startup refusal and later idle recovery in the offline fixtures.

## Log
- 2026-12-14T21:08:21Z [codex] created
- 2026-12-14T21:08:21Z [codex] claimed (ttl=1h)
- 2026-12-14T21:08:54Z [codex] note: Confirmed that sw_scan filters work correctly. The dashboard replaces all details with Blocked and the waiting string is constant even when the blocker or its owner changes. Using one snapshot for the dashboard, plain reporting and read-only diagnosis. Queue routing and claims remain unchanged.
- 2026-12-14T21:13:59Z [codex] note: Added sw_summary, dashboard and plain rendering, a read-only swarm --explain path with bounded traversal, and dependency change logging. An initial strict C99 build succeeded. Next cover the blocked test queue and owner transitions in offline fixtures and review the final build. No tests run by this coding worker.
- 2026-12-14T21:15:47Z [codex] updated
- 2026-12-14T21:22:28Z [codex] note: Added launch refusal before harness, profile and terminal setup. Startup sync precedes the queue decision. One available ticket admits a swarm and later blocked scans stay live with the cause visible. Covered startup for all queues and terminal modes, local explanation, linked starts, owner changes, compact display and recovery. Final review and strict C99 build in progress. Test execution reserved for the linked test.
- 2026-12-14T21:25:52Z [codex] done: 5d5117738eab2892272f80bde78079dfc9430432 published to feature/swarm and main. Strict C99 build and installation complete. No regression tests run by this coding worker. Execution pending on tk-577f6a. | implemented 1=sw_snapshot, sw_summary and sw_trace share effective queue, claim and dependency data across roles. test_blocked_start covers held, expired, missing, cancelled, shared and cross-queue blockers. | implemented 2=sw_dashboard and sw_plain_wait show causes and owner changes with terminal clipping and deduplication. swarm --explain is read-only. test_blocked_dashboard, test_live_dashboard and test_store_and_wait_states cover compact, plain and live behavior. | implemented 3=Added standalone selection for test_blocked_start and test_blocked_dashboard, synced queue coverage in tests/test_sync.py and documented the workflow in README.md and skill/agenticket/SKILL.md. Strict C99 build and diff review complete. | implemented 4=cmd_swarm refreshes the launch base and refuses a queue with zero ready tickets before model queries or UI creation, including --once. sw_scan keeps working after launch. test_launch_dependencies, test_blocked_start and test_blocked_dashboard cover refusal and recovery. | tests NOT RUN, pending tk-577f6a
