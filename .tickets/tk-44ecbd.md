---
id: tk-44ecbd
type: bug
status: done
priority: high
title: Run full-access swarm workers unattended across supported harnesses
created_at: 2026-12-13T10:41:08Z
updated_at: 2026-12-13T11:14:00Z
created_by: codex
tags: swarm, claude
depends_on:
---

Launching ten interactive Claude workers together on a trusted checkout shows the Bypass Permissions startup dialog in every tab before any worker starts its ticket. In agenticket.c sw_harness already requests --dangerously-skip-permissions. sw_prepare_claude prepares workspace trust, which is a separate choice. Optional plugin dialogs can appear even after the initial confirmation and models can ask interactive questions.
1. Reproduce the warning and a language server suggestion with isolated Claude profiles. Check the unattended controls provided by the other built-in harnesses.
2. Keep full access on by default for interactive and plain launches. Supply the decision guidance and unattended options for the worker invocation, including the startup disclaimer. Keep the profile free of new global preferences and do not install plugins or answer arbitrary terminal input. Preserve --no-full-access, harness selection, account, model, effort, native tabs and ticket lifecycle.
3. Exercise real CLI startup and extend tests/test_swarm.py for both access modes and the desktop launch path. Document the behavior and run make test.

## Log
- 2026-12-13T10:41:08Z [codex] created
- 2026-12-13T10:41:13Z [codex] claimed (ttl=45m)
- 2026-12-13T10:47:19Z [codex] updated
- 2026-12-13T11:10:45Z [codex] note: Reproduced the separate Claude bypass, project server and LSP dialogs. In agenticket.c full-access launches use worker-scoped settings and temporary Claude pane state. Ten concurrent real Claude CLIs on a local scripted backend each edited a Rust file and started rust-analyzer without a prompt. Checked Codex and OMP startup. Next verify guidance on replacement panes under an older supervisor, rerun make test and publish.
- 2026-12-13T11:14:00Z [codex] done: Fixed in 464fb25. Full-access swarm workers get unattended launch settings and routine decision guidance. Claude uses temporary pane state and session language servers. make test passed. Verified 10 concurrent interactive Claude workers each edited Rust and started rust-analyzer with a scripted local model. Checked live replacements, account reuse and Codex and OMP startup. Pi and Antigravity covered by launcher tests.
