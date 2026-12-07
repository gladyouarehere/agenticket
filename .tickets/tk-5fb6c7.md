---
id: tk-5fb6c7
type: task
status: done
priority: medium
title: Port tmux sessions and ticket windows to the native binary
created_at: 2026-12-07T00:42:53Z
updated_at: 2026-12-07T01:11:42Z
created_by: maintainer
tags: swarm
depends_on: tk-8976dd
---

Implement this part of the built-in agenticket swarm command in agenticket.c. Port the tmux branches of open_terminal and open_worker_view from agenticket-swarm. Support starting from an ordinary terminal and from an existing tmux client. Open a dedicated named session with Supervisor as its first window, then a background log window for each assigned ticket. Resolve the supervisor pane to its session before creating worker windows. Preserve the project directory and literal arguments in both entry paths.

Acceptance: run against a private tmux socket with a PTY and local fixture workers. Verify the supervisor stays focused, both live logs are visible, and detaching permits continued dispatch. With two active tickets and a third queued, Ctrl-C in Supervisor leaves the third open and both assigned workers complete. Confirm no pre-existing session or window is removed.

## Log
- 2026-12-07T00:42:53Z [maintainer] created
- 2026-12-07T00:49:11Z [maintainer] updated
- 2026-12-07T01:11:42Z [maintainer] done: Implemented in 064789c. Verified launching inside and outside tmux on private servers. After Ctrl-C both workers finished and the queued ticket stayed open.
