---
id: tk-db1a8a
type: task
status: done
priority: medium
title: Port swarm options and model selection to C
created_at: 2026-12-07T00:42:52Z
updated_at: 2026-12-07T01:11:42Z
created_by: maintainer
tags: swarm
depends_on:
---

Port main's public option parsing, harness_worker, worker_spec and rotation from the current agenticket-swarm script into agenticket.c, following the existing cmd_* argument parsing pattern. Preserve the positive count, Codex default, repeated --codex/--omp/--pi/--claude flags, optional MODEL[:LEVEL], custom launcher paths, legacy --worker/--shuffle/--watch, --once, --note, --dir and mutually exclusive terminal selectors. Keep English help and diagnostics. Pass the prompt and note literally and build native harness arguments without shell expansion.

Acceptance: table-driven checks verify argv for all four harnesses, provider-qualified IDs including openrouter/minimax/minimax-m4, colon tags such as :free and :8b, supported reasoning levels and repeated selections. Every shuffled cycle contains each selection once. Invalid combinations or missing executables fail before claiming work. Test --help outside a repository.

## Log
- 2026-12-07T00:42:52Z [maintainer] created
- 2026-12-07T00:49:11Z [maintainer] updated
- 2026-12-07T01:11:42Z [maintainer] done: Implemented in 064789c. Verified harness arguments, model selection, reasoning levels, rotation and custom launchers with offline integration tests.
