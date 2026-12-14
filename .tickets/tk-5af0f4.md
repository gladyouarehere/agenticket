---
id: tk-5af0f4
type: bug
status: done
priority: high
title: Keep Claude swarm workers connected to the selected account across token refresh and login
created_at: 2026-12-14T17:38:38Z
updated_at: 2026-12-14T17:47:18Z
created_by: codex
tags: swarm, auth
depends_on:
---

Interactive Claude workers share .credentials.json through a file symlink in sw_claude_pane. An atomic replacement detaches the pane and separates refresh coordination. A later login in the selected profile can no longer reach the pane. This happened to multiple active workers. Preserve normal unattended launches without copying secrets, relaying credentials, or interfering with running sessions.
1. Make interactive Claude launches use the selected profile's actual credential store and refresh coordination, including the default account, explicit profiles, persistent desktop environment overrides and older supervisor packets. Keep trust and startup decisions scoped to the session, keep transcripts, settings, plugins, access modes and cleanup intact. Do not write login state from agenticket.
2. Check Codex, Antigravity, OMP and Pi for the same failure mode and avoid introducing new credential stores. Preserve direct and custom launch behavior.
3. Exercise concurrent workers with synthetic credentials including atomic token rotation, login after startup and profile isolation. Check unattended startup and native session behavior. Update README and skill guidance, run the offline suite and refresh the installed CLI and skill after publication.

## Log
- 2026-12-14T17:38:38Z [codex] created
- 2026-12-14T17:38:43Z [codex] claimed (ttl=2h)
- 2026-12-14T17:42:18Z [codex] note: Verified the installed Claude Code with synthetic credentials and networking disabled. CLAUDE_SECURESTORAGE_CONFIG_DIR selects both the credential file and the OAuth refresh lock. The empty value uses the default login. Implemented the override at both launch boundaries, including fallback for earlier supervisors, and excluded private auth files from the per-pane links. Other built-in harnesses have no per-file auth links. Adding concurrency and login coverage.
- 2026-12-14T17:47:18Z [codex] done: Published e124ad2 on feature/swarm. All make test checks passed. Verified credential and lock location with the native Linux CLI offline. No external login or live provider expiry required. | implemented 1=In e124ad2 sw_claude_profile and sw_claude_command pin the secure store through the supervisor and worker launches. sw_claude_pane excludes credentials, locks and their temporary files. test_claude_old_supervisor and test_desktop_sessions cover legacy and stale desktop environments. | implemented 2=Reviewed sw_harness and sw_run_pane. Codex, Antigravity, OMP and Pi do not link login files. test_native_full_access and test_full_access verify the native profile environment and launch flags, including plain Claude and custom workers. | implemented 3=Ten concurrent panes in test_claude_trust all observed a credential replacement and a subsequent login with their private settings intact. README and bundled skill describe the behavior. make test passed. Network-isolated Claude Code 2.1.346 with synthetic credentials read the selected store and created its refresh lock there for default, explicit, separate and empty overrides.
