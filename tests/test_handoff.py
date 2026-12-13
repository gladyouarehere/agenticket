#!/usr/bin/env python3
"""Exercise claim handoffs in real repositories and worker processes."""
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time

BIN = str(Path(sys.argv[1]).resolve())


def run(cwd, *args, ok=True):
    p = subprocess.run(args, cwd=cwd, text=True, stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE)
    if ok:
        assert p.returncode == 0, (args, p.returncode, p.stdout, p.stderr)
    else:
        assert p.returncode != 0, (args, p.stdout, p.stderr)
    return p.stdout


def cli(cwd, *args, ok=True, json_output=True):
    out = run(cwd, BIN, *args, *(['--json'] if json_output else []), ok=ok)
    return json.loads(out) if ok and json_output else out


def git(cwd, *args):
    return run(cwd, 'git', *args)


def new_ticket(repo, title):
    return cli(repo, 'add', '--title', title, '--depends-on', '')['id']


def handoff(claim, reason, actor, branch, note):
    h = claim['handoff']
    assert h['reason'] == reason and h['previous_by'] == actor, h
    assert h['branch'] == branch, h
    if note is None:
        assert h['last_note'] is None, h
    else:
        assert note in h['last_note'] and actor in h['last_note'], h
        assert any(c.isdigit() for c in h['last_note']), h


def worker(repo, tree, ticket):
    claim = cli(repo, 'claim', ticket, '--by', 'first', '--pid', str(os.getpid()), '--ttl', '1h')
    assert claim['handoff'] is None
    token = claim['claim_token']
    cli(tree, 'workspace', ticket, '--token', token)
    (Path(tree) / 'tracked.txt').write_text('unfinished edit\n')
    (Path(tree) / 'untracked.txt').write_text('untracked work\n')
    cli(tree, 'comment', ticket, 'First diagnosis, now superseded', '--by', 'first')
    cli(tree, 'comment', ticket, 'Real progress before crash', '--by', 'first')
    print(token, flush=True)
    signal.pause()


def expiring_worker(repo, tree, ticket):
    claim = cli(repo, 'claim', ticket, '--by', 'slow', '--ttl', '1h')
    cli(tree, 'workspace', ticket, '--token', claim['claim_token'])
    cli(tree, 'heartbeat', ticket, '--token', claim['claim_token'], '--ttl', '1s')
    print(claim['claim_token'], flush=True)
    signal.pause()


def successor(repo, ticket):
    claim = cli(repo, 'claim', '--next', '--by', 'second', '--ttl', '1h')
    assert claim['id'] == ticket
    handoff(claim, 'pid_dead', 'first', 'agent/recovery', 'Real progress before crash')
    # Parse porcelain records, not whitespace: worktree paths may contain spaces.
    paths = {}
    path = None
    for line in git(repo, 'worktree', 'list', '--porcelain').splitlines():
        if line.startswith('worktree '):
            path = line[len('worktree '):]
        elif line.startswith('branch refs/heads/'):
            paths[line[len('branch refs/heads/'):]] = path
    tree = Path(paths[claim['handoff']['branch']])
    assert ' ' in str(tree)
    assert (tree / 'tracked.txt').read_text() == 'unfinished edit\n'
    assert (tree / 'untracked.txt').read_text() == 'untracked work\n'
    (tree / 'tracked.txt').write_text('completed edit\n')
    cli(tree, 'done', ticket, '--by', 'second', '--token', claim['claim_token'])
    print(tree, flush=True)


def test_completion(repo, tree):
    marker = repo / '.agenticket-require-completion'
    marker.touch()
    try:
        tid = cli(repo, 'add', '--title', 'Full scope', '--depends-on', '',
                  '--body', '1. Build\n  1. nested\n3) Connect\n10. Prove it')['id']
        token = cli(tree, 'claim', tid, '--by', 'developer')['claim_token']
        args = ('--token', token, '--note', '1234567 smoke connected two clients')
        first = ('--implemented', '1=source and test')
        last = ('--implemented', '10=real client probe')
        for invalid in [(), first, (*first, *last), (*first, *last, '--implemented', '3=  '),
                        (*first, *last, '--implemented', '3=source and test'),
                        (*first, *last, '--implemented', '3=wire.c', *first),
                        (*first, *last, '--implemented', '3=wire.c', '--implemented', '2=unknown')]:
            cli(tree, 'done', tid, *args, *invalid, ok=False)
        valid = (*first, *last, '--implemented', '3=wire.c ' + 'x'*1100 + ' saved-end')
        cli(tree, 'done', tid, '--token', token, *valid, ok=False)
        cli(tree, 'release', tid, *args, ok=False)
        cli(tree, 'release', tid, '--token', token, '--blocked', '--note', '\t', ok=False)
        assert cli(repo, 'show', tid)['status'] == 'in_progress'
        cli(tree, 'done', tid, *args, *valid)
        saved = run(repo, BIN, 'show', tid)
        assert 'implemented 10=real client probe' in saved and 'saved-end' in saved
        plain = new_ticket(repo, 'Unnumbered')
        token = cli(tree, 'claim', plain, '--by', 'developer')['claim_token']
        cli(tree, 'release', plain, '--token', token, '--by', 'developer', '--blocked', '--note', 'Requires device')
        next_claim = cli(repo, 'claim', plain)
        handoff(next_claim, 'blocked', 'developer', None, 'Requires device')
        cli(repo, 'done', plain, '--token', next_claim['claim_token'], '--note', 'Checked device', *first)
    finally:
        marker.unlink()


def main():
    with tempfile.TemporaryDirectory(prefix='agenticket handoff ') as tmp:
        repo = Path(tmp) / 'repo'
        repo.mkdir()
        git(repo, 'init', '-q')
        git(repo, 'config', 'user.name', 'Test Agent')
        git(repo, 'config', 'user.email', 'agent@example.invalid')
        (repo / 'tracked.txt').write_text('original\n')
        git(repo, 'add', 'tracked.txt')
        git(repo, 'commit', '-qm', 'initial')
        tree = Path(tmp) / 'worker with spaces'
        git(repo, 'worktree', 'add', '-qb', 'agent/recovery', str(tree))
        test_completion(repo, tree)
        ticket = new_ticket(repo, 'recover interrupted edits')
        process = subprocess.Popen([sys.executable, __file__, BIN, 'worker', str(repo),
                                    str(tree), ticket], stdout=subprocess.PIPE, text=True)
        try:
            token = process.stdout.readline().strip()
            assert token, 'worker failed before checkpoint'
            cli(repo, 'claim', ticket, '--by', 'intruder', ok=False)
            cli(repo, 'workspace', ticket, '--token', token, ok=False)
            cli(tree, 'workspace', ticket, '--token', 'stale', ok=False)
            detached = Path(tmp) / 'detached'
            git(repo, 'worktree', 'add', '-q', '--detach', str(detached))
            cli(detached, 'workspace', ticket, '--token', token, ok=False)
            git(repo, 'worktree', 'remove', str(detached))
            foreign = Path(tmp) / 'foreign'
            foreign.mkdir()
            git(foreign, 'init', '-q')
            git(foreign, '-c', 'user.name=Test', '-c', 'user.email=test@example.invalid',
                'commit', '-q', '--allow-empty', '-m', 'fixture')
            foreign_tree = Path(tmp) / 'foreign linked'
            git(foreign, 'worktree', 'add', '-qb', 'worker', str(foreign_tree))
            new_ticket(foreign, 'unrelated work')
            cli(foreign_tree, '--dir', str(repo / '.tickets'), 'workspace', ticket,
                '--token', token, ok=False)
        finally:
            process.kill()
            process.wait()
            process.stdout.close()
        assert process.returncode == -signal.SIGKILL
        assert cli(repo, 'reap')['reaped'] == 1
        cli(tree, 'heartbeat', ticket, '--by', 'first', '--token', token, ok=False)
        run(repo, sys.executable, __file__, BIN, 'successor', str(repo), ticket)
        assert (tree / 'tracked.txt').read_text() == 'completed edit\n'
        assert cli(repo, 'show', ticket)['status'] == 'done'
        cli(repo, 'reopen', ticket)
        fresh = cli(repo, 'claim', ticket, '--by', 'after-reopen')
        assert fresh['handoff'] is None
        cli(repo, 'done', ticket, '--token', fresh['claim_token'])

        # A crash before any checkpoint must not invent a branch or progress note.
        early = new_ticket(repo, 'early crash')
        sleeper = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'])
        try:
            first = cli(repo, 'claim', early, '--by', 'early', '--pid', str(sleeper.pid))
            assert first['handoff'] is None
            sleeper.kill()
            sleeper.wait()
            human = cli(repo, 'claim', early, '--by', 'human', json_output=False)
            assert 'No progress note' in human, human
            cli(repo, 'claim', early, '--by', 'other', ok=False)
            forced = cli(repo, 'claim', early, '--by', 'forced', '--force')
            handoff(forced, 'force', 'human', None, None)
            cli(repo, 'release', early, '--by', 'forced', '--token', forced['claim_token'],
                '--note', 'Paused for review')
            released = cli(repo, 'claim', early, '--by', 'resumer')
            handoff(released, 'released', 'forced', None, 'Paused for review')
            cli(repo, 'done', early, '--token', released['claim_token'])
        finally:
            if sleeper.poll() is None:
                sleeper.kill()
                sleeper.wait()

        continuity = new_ticket(repo, 'preserve progress')
        first = cli(repo, 'claim', continuity, '--by', 'author')
        cli(repo, 'comment', continuity, 'Keep this progress', '--by', 'author')
        cli(repo, 'release', continuity, '--by', 'author', '--token', first['claim_token'])
        second = cli(repo, 'claim', continuity, '--by', 'next')
        handoff(second, 'released', 'author', None, 'Keep this progress')
        cli(repo, 'release', continuity, '--by', 'next', '--token', second['claim_token'])
        third = cli(repo, 'claim', continuity, '--by', 'last')
        h = third['handoff']
        assert h['reason'] == 'released' and h['previous_by'] == 'next'
        assert h['branch'] is None and 'Keep this progress' in h['last_note']
        assert 'author' in h['last_note']
        cli(repo, 'done', continuity, '--token', third['claim_token'])

        # Lease expiry is not evidence that the old worker stopped or its worktree is free.
        expiry = new_ticket(repo, 'expired worker still running')
        sleeper = subprocess.Popen([sys.executable, __file__, BIN, 'expiring',
                                    str(repo), str(tree), expiry],
                                   stdout=subprocess.PIPE, text=True)
        try:
            old_token = sleeper.stdout.readline().strip()
            assert old_token, 'expiring worker failed before checkpoint'
            time.sleep(2)
            assert sleeper.poll() is None
            assert cli(repo, 'reap')['reaped'] == 1
            new = cli(repo, 'claim', expiry, '--by', 'replacement')
            handoff(new, 'lease_expired', 'slow', 'agent/recovery', None)
            cli(tree, 'workspace', expiry, '--token', old_token, ok=False)
            assert sleeper.poll() is None
            cli(repo, 'done', expiry, '--token', new['claim_token'])
        finally:
            sleeper.kill()
            sleeper.wait()
            sleeper.stdout.close()

        # Missing and moved worktrees are discovered through Git, never stored paths.
        moved = new_ticket(repo, 'move workspace')
        claim = cli(repo, 'claim', moved, '--by', 'mover')
        cli(tree, 'workspace', moved, '--token', claim['claim_token'])
        new_tree = Path(tmp) / 'moved worktree'
        git(repo, 'worktree', 'move', str(tree), str(new_tree))
        cli(new_tree, 'release', moved, '--by', 'mover', '--token', claim['claim_token'])
        recovered = cli(repo, 'claim', moved, '--by', 'finder')
        handoff(recovered, 'released', 'mover', 'agent/recovery', None)
        listing = git(repo, 'worktree', 'list', '--porcelain')
        assert f'worktree {new_tree}\n' in listing and f'worktree {tree}\n' not in listing
        cli(repo, 'done', moved, '--token', recovered['claim_token'])
        git(repo, 'worktree', 'remove', '--force', str(new_tree))
        listing = git(repo, 'worktree', 'list', '--porcelain')
        assert 'branch refs/heads/agent/recovery\n' not in listing

        missing = new_ticket(repo, 'missing workspace')
        # A recorded branch remains a locator even after its worktree disappears.
        git(repo, 'worktree', 'add', '-q', str(new_tree), 'agent/recovery')
        claim = cli(repo, 'claim', missing, '--by', 'departed')
        cli(new_tree, 'workspace', missing, '--token', claim['claim_token'])
        cli(new_tree, 'release', missing, '--by', 'departed', '--token', claim['claim_token'])
        git(repo, 'worktree', 'remove', '--force', str(new_tree))
        recovered = cli(repo, 'claim', missing, '--by', 'finder')
        handoff(recovered, 'released', 'departed', 'agent/recovery', None)
        assert 'branch refs/heads/agent/recovery\n' not in git(repo, 'worktree', 'list', '--porcelain')
        cli(repo, 'done', missing, '--token', recovered['claim_token'])
    print('PASS: subprocess claim handoff and worktree recovery')


if __name__ == '__main__':
    os.environ.pop('AGENTICKET_DIR', None)
    os.environ.pop('AGENTICKET_AGENT', None)
    if len(sys.argv) > 2 and sys.argv[2] == 'worker':
        worker(*sys.argv[3:])
    elif len(sys.argv) > 2 and sys.argv[2] == 'successor':
        successor(*sys.argv[3:])
    elif len(sys.argv) > 2 and sys.argv[2] == 'expiring':
        expiring_worker(*sys.argv[3:])
    else:
        main()
