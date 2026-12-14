---
id: tk-fadca4
type: bug
status: done
priority: critical
title: Restore supervisor Ctrl-C to stop dispatch and let assigned workers finish
created_at: 2026-12-14T18:34:01Z
updated_at: 2026-12-14T18:43:58Z
created_by: codex
tags: swarm
depends_on:
---

Supervisor Ctrl-C used to stop dispatch while assigned workers finished. The cancellation introduced in tk-0f4422 instead stopped a running test batch, including checks that had been active for over twenty minutes. Restore graceful dispatch shutdown for all queues and backends.
1. Remove supervisor SIGINT cancellation and protect launch races. Ctrl-C must stop new assignments, leave all assigned workers, child processes, tabs, leases and finishing sessions intact, and let the supervisor exit promptly. Bind Ctrl-K in the foreground supervisor terminal to cancel only this swarm and return unfinished tickets. Keep graceful handling of Ctrl-backslash, TERM and HUP and preserve worker crash recovery and the Claude credential fix.
2. Update the dashboard, plain output, help, interactive demo, README and bundled skill to describe supervisor and worker controls.
3. Exercise real terminal Ctrl-C and Ctrl-K and supervisor signals across plain and interactive backends with disposable fixtures. Check for no new assignments, continued work and completion, ownership, startup, concurrent supervisors and recovery from actual worker crashes. Run the offline suite and refresh the installed CLI and skill.

## Log
- 2026-12-14T18:34:01Z [codex] created
- 2026-12-14T18:34:01Z [codex] claimed (ttl=1h)
- 2026-12-14T18:36:53Z [codex] updated
- 2026-12-14T18:40:12Z [codex] note: Separated supervisor Ctrl-C from keeper cancellation and reserved Ctrl-K for the foreground supervisor. The first terminal checks passed across plain, tmux, Herdr and Herdr Desktop fixtures. Checking concurrent swarms, signals, handoffs and the full offline suite next.
- 2026-12-14T18:43:58Z [codex] done: 47f0550 passed make test and git diff --check. Tested only with disposable workers. Local installation follows the main fast-forward. Existing supervisors keep their original bindings. | implemented 1=47f0550 separates supervisor drain signals from Ctrl-K cancellation. Foreground PTY checks kept the original claim, worker and background job through Ctrl-C, including a Herdr Desktop Claude test assignment. A private build paused immediately before setsid verified that Ctrl-C preserved that launch and Ctrl-K returned its claim. | implemented 2=47f0550 updates the dashboard, startup text, help, README, demo and bundled skill. The PTY checks verify both dashboard widths and suppress the cancellation shortcut for piped input. The demo passes bash -n. | implemented 3=47f0550 adds controlling terminal tests across plain, tmux, Herdr and Herdr Desktop fixtures. The offline suite passed, including concurrent swarms, ownership changes, blocked handoffs, finishing sessions, cancellation during launch, detached tools, crash recovery and shared Claude account storage.
