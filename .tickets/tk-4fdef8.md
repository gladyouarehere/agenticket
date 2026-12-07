---
id: tk-4fdef8
type: task
status: done
priority: medium
title: Ship one C binary and verify build, upgrade and execution without Python
created_at: 2026-12-07T00:42:53Z
updated_at: 2026-12-07T01:11:42Z
created_by: maintainer
tags: swarm
depends_on: tk-88a72d, tk-eecfae, tk-2d4954, tk-5fb6c7
---

In agenticket.c, route the swarm case of run_cli directly to cmd_swarm(opt_dir, sub_argc, sub_argv), following the existing cmd_* dispatch pattern. Build the production command from that same C source file. Remove the Python agenticket-swarm implementation and its exec trampoline. Update Makefile install, install-all, uninstall, clean and sanitizer targets. Handle an upgrade from the installed Python helper so the old script cannot be selected accidentally. Install agenticket as the sole executable for ticket and swarm commands. Update the English README and bundled skill to describe dependencies accurately, retaining the MiniMax M4 example.

Acceptance: build, install to a temporary prefix, run and uninstall with python and python3 unavailable. From outside the source tree run the installed binary's help and a complete --plain --once assignment with the shell/C fixture; check the commit and done ticket. Cover clean install and upgrade over the previous layout, exercise the native terminal paths, and run make test and make test-san. Preserve the project's Linux and macOS build portability. Existing Python developer tests may remain; building, installing and using the product must never invoke Python.

## Log
- 2026-12-07T00:42:53Z [maintainer] created
- 2026-12-07T00:49:11Z [maintainer] updated
- 2026-12-07T01:11:42Z [maintainer] done: Implemented in 064789c. Built, installed, upgraded, ran an assignment and uninstalled on a PATH without Python. Both test suites passed.
