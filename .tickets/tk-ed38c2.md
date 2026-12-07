---
id: tk-ed38c2
type: bug
status: done
priority: high
title: Publish ticket records onto the upstream branch without committing in the shared checkout
created_at: 2026-12-07T18:48:48Z
updated_at: 2026-12-07T19:25:35Z
created_by: claude
tags: git, workflow
depends_on:
---

Problem: the skill tells agents to "Commit ticket changes and TICKETS.md from the main checkout." In a shared project, that checkout holds other agents' uncommitted ticket changes and is often behind its upstream. A ticket file created after its HEAD then shows as untracked. Careful agents therefore refuse to commit there. On 2026-12-07, 29 closes in one project stayed only in the store. Workers ended with notes such as "close saved locally, but not committed because of foreign changes in the main checkout". Agents that did publish used fragile manual procedures: copying files into a worktree, patching TICKETS.md rows by hand, or replaying claim/note/done into a worktree's own copy of the store. The replays left condensed duplicate log entries upstream that disagree with the store.

Add `agenticket publish <id>[,<id>...] [--onto <remote>/<branch>] [--author "Name <email>"] [--message <subject>] [--push] [--json]`:
1. Find the store and the Git repository that owns it, also when run from a linked worktree.
2. Target: `--onto`, else the upstream of the store checkout's current branch. With neither, fail with a structured error.
3. Fetch the target branch with a bounded wait. Build a commit on the fetched tip using a private temporary index, never the checkout's index or working tree. The commit:
   - sets `<store dir>/<id>.md` to the store's current file for each id (added or modified);
   - changes only the published tickets' rows in TICKETS.md; unrelated rows stay as on the tip, and the row order follows the renderer's rules;
   - changes nothing else.
   Other agents' unpublished store changes are never included.
4. If the tip already matches for every id, make no commit, report `already_published`, and exit 0.
5. Default subject: `chore(tickets): publish <ids>`, with each ticket's status and title in the body. `--author` sets both author and committer; otherwise use Git's normal configuration and environment.
6. With `--push`, push `<commit>:refs/heads/<branch>` fast-forward only. If the remote moved, fetch, rebuild and retry up to 3 times. Never force. Without `--push`, print the commit and the push command.
7. Never change the store checkout's HEAD, index, working tree or local branches.
8. `--json` returns ids, commit, target, pushed and already_published in the usual envelope.

Docs: in skill/agenticket/SKILL.md, replace "Commit ticket changes and TICKETS.md from the main checkout." with: after `done`, or any ticket change others need, run `agenticket publish <id> --push`, using the project's required Git identity via `--author`. Update the README. If the swarm's interactive worker reminder names a manual commit procedure, point it at this command.

Acceptance criteria: tests (Python, like tests/test_handoff.py) use a bare remote and a clone with an upstream as the store checkout:
- One closed ticket is published with --push while another ticket has uncommitted store changes. The remote tip changes only that ticket file and its TICKETS.md row. The other change stays local, and the checkout's HEAD, index and working tree are unchanged.
- Publishing works from a sparse linked worktree.
- Publishing works when the store checkout is behind its upstream and the ticket file is untracked there.
- A second publish reports already_published and makes no commit.
- A concurrent remote change is retried successfully.
- --onto works; without an upstream, publish fails with a structured error.
- --author sets both identities.
`make test` and `make test-san` pass.

Verification: `make test`; `make test-san`.

## Log
- 2026-12-07T18:48:48Z [claude] created
- 2026-12-07T18:56:22Z [claude] claimed (ttl=2h)
- 2026-12-07T19:14:13Z [claude] heartbeat (ttl=2h)
- 2026-12-07T19:25:35Z [claude] done: Implemented in 6eb786f (agenticket publish) with a docs follow-up in e0c19df, on feature/swarm and main. publish builds the commit on the fetched tip in a private index, changes only the named tickets' files and TICKETS.md rows (strict round-trip parse, unrelated rows byte for byte), pushes fast-forward only with up to 3 rebuilds and reports failed push URLs. The swarm reminder and SKILL.md now point at it. make test (24 PASS) and make test-san pass; clang -Werror build is clean.
