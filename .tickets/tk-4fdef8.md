---
id: tk-4fdef8
type: task
status: open
priority: medium
title: Ship one C binary and verify build, upgrade and execution without Python
created_at: 2026-12-07T00:42:53Z
updated_at: 2026-12-07T00:42:53Z
created_by: maintainer
tags: swarm-c
depends_on: tk-88a72d, tk-eecfae, tk-2d4954, tk-5fb6c7
---

Switch run_cli in agenticket.c to native swarm dispatch. Remove the Python agenticket-swarm implementation and its exec trampoline. Update Makefile install, install-all, uninstall, clean and sanitizer targets. Handle an upgrade from the installed Python helper so the old script cannot be selected accidentally. If preserving the direct agenticket-swarm invocation, route it to the same compiled executable. Update the English README and bundled skill to describe dependencies accurately, retaining the MiniMax M4 example.

Acceptance: build, install to a temporary prefix, run and uninstall with python and python3 unavailable. From outside the source tree run the installed binary's help and a complete --plain --once assignment with the shell/C fixture; check the commit and done ticket. Cover clean install and upgrade over the previous layout, exercise the native terminal paths, and run make test and make test-san. Preserve the project's Linux and macOS build portability. Existing Python developer tests may remain; building, installing and using the product must never invoke Python.

## Log
- 2026-12-07T00:42:53Z [maintainer] created
