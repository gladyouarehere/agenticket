---
id: tk-50e3ea
type: improvement
status: open
priority: medium
title: Document repo-relative path and no-PII rules in SKILL.md and README.md
created_at: 2026-12-03T00:15:42Z
updated_at: 2026-12-03T00:15:42Z
created_by: agent
tags: docs, skill, portability
---

## Problem
Even with CLI-level guardrails, AI agents reading `skill/agenticket/SKILL.md` should know upfront to keep tickets portable and machine-independent so anyone cloning the repository can work from `.tickets/*.md` cleanly.

## Requirements
1. Update `skill/agenticket/SKILL.md` (`## Guidelines for Agents`) to explicitly require:
   - Always use **repository-relative paths** (relative to the Git root, e.g. `src/foo.c`, `../sibling-repo/...`) in ticket titles, bodies, comments, and notes.
   - Never include machine-local absolute paths (`/home/<user>/...`, `/Users/<user>/...`, `C:\Users\<user>\...`), local OS usernames, hostnames, or personal data in `.tickets/*.md`.
   - Use role-based `--by <agent-role>` values (or rely on the anonymous default `"agent"`).
2. Update `README.md` to document the portability and privacy protections (repo-relative path guardrails, anonymous default actor, hashed host fingerprint for `--pid` checks) and note re-running `./install-skills.sh` for `--copy` skill installations.

## Acceptance Criteria
- `skill/agenticket/SKILL.md` stays concise and clearly states the relative-path and no-PII rules.
- `README.md` accurately matches the implemented CLI behavior.

## Log
- 2026-12-03T00:15:42Z [agent] created
