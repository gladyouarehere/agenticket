---
id: tk-d35a5d
type: improvement
status: done
priority: medium
title: Show swarm dispatch in Herdr or tmux and drain assigned work on stop
created_at: 2026-12-07T00:29:25Z
updated_at: 2026-12-07T00:40:20Z
created_by: maintainer
depends_on:
---

Launch the deterministic supervisor in a visible multiplexer terminal, show assignments, capacity and progress, and stop dispatch on Ctrl-C while current tickets finish and integrate. Verify in disposable repositories.

## Log
- 2026-12-07T00:29:25Z [maintainer] created
- 2026-12-07T00:29:30Z [maintainer] claimed (ttl=2h)
- 2026-12-07T00:40:20Z [maintainer] done: Implemented in d5c5e94. Two live worker assignments completed in Herdr. In tmux two assignments completed after the supervisor exited and the third stayed open. Regular and sanitizer tests passed.
