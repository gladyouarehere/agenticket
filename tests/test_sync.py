"""Integration base, safe checkout updates and repeated swarm dispatch with real Git."""
import fcntl
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

BIN = str(Path(sys.argv[1]).resolve())


def run(repo, *args, ok=True, env=None):
    p = subprocess.run(args, cwd=repo, text=True, capture_output=True, timeout=30, env=env)
    assert (p.returncode == 0) == ok, (args, p.returncode, p.stdout, p.stderr)
    return p


def git(repo, *args):
    return run(repo, 'git', *args).stdout.strip()


def cli(repo, *args, ok=True, env=None):
    p = run(repo, BIN, *args, '--json', ok=ok, env=env)
    return json.loads(p.stdout if ok else p.stderr)


def add(repo, title, depends=''):
    return cli(repo, 'add', '--title', title, '--depends-on', depends)['id']


def commit(repo, line):
    (repo / 'feature').write_text(line)
    git(repo, 'add', 'feature')
    git(repo, 'commit', '-qm', line)
    git(repo, 'push', '-q', 'origin', 'HEAD:release')
    return git(repo, 'rev-parse', 'HEAD')


def checkout(base):
    remote, store, other = (base / name for name in ['server', 'store', 'other'])
    git(base, 'init', '-q', '-b', 'release', '--bare', str(remote))
    git(base, 'clone', '-q', str(remote), str(other))
    ticket = add(other, 'First')
    (other / 'local').write_text('tracked')
    git(other, 'add', '.')
    commit(other, 'seed')
    git(base, 'clone', '-qo', 'shared', str(remote), str(store))
    git(store, 'branch', '-m', 'main')
    return store, other, ticket


def snapshot(repo):
    return (git(repo, 'rev-parse', 'HEAD'), git(repo, 'ls-files', '--stage'),
            {p.name: p.read_bytes() for p in list((repo / '.tickets').glob('*.md')) +
             [repo / 'TICKETS.md', repo / 'feature', repo / 'local']})


def test_checkout(base):
    repo, other, tid = checkout(base)
    # A worker publishes from a sparse linked worktree, then another claim
    # updates that record. Its live token and the untracked ticket must survive.
    tree = base / 'linked'
    git(repo, 'worktree', 'add', '-qb', 'worker', str(tree))
    git(tree, 'sparse-checkout', 'set', '--no-cone', '/*', '!/.tickets/', '!/TICKETS.md')
    fresh = add(tree, 'Filed while behind')
    cli(tree, 'comment', tid, 'published')
    published = cli(tree, 'publish', tid + ',' + fresh, '--push')['commit']
    assert git(repo, 'rev-parse', 'HEAD') != published
    token = cli(tree, 'claim', tid)['claim_token']
    cli(tree, 'comment', fresh, 'unpublished')
    git(other, 'pull', '--ff-only')
    incoming = add(other, 'New ticket from another machine')
    git(other, 'add', '.')
    tip = commit(other, 'dependency')
    (repo / 'local').write_text('unsaved notes')
    before = snapshot(repo)
    assert run(repo, BIN, 'sync', '--base-only').stdout.strip() == tip
    assert snapshot(repo) == before
    with (repo / '.tickets/.lock').open('r+') as lock:
        fcntl.lockf(lock, fcntl.LOCK_EX)
        assert 'ticket store busy' in cli(repo, 'sync', ok=False)['error']
        assert snapshot(repo) == before
    result = cli(repo, 'sync')
    assert result['base'] == result['tip'] == tip and 'advanced' in result['status'], result
    assert git(repo, 'rev-parse', 'HEAD') == git(repo, 'rev-parse', 'shared/release') == tip
    assert git(repo, 'diff', '--cached') == '' and git(repo, 'diff', '--', 'feature') == ''
    assert (repo / 'feature').read_text() == 'dependency'
    after = snapshot(repo)[2]
    for path, data in before[2].items():
        if path != 'feature':
            assert after[path] == data, path
    assert cli(repo, 'show', incoming)['status'] == 'open'
    assert not (tree / '.tickets').exists() and git(tree, 'rev-parse', 'HEAD') == before[0]
    cli(tree, 'heartbeat', tid, '--token', token)
    assert 'in sync' in cli(repo, 'sync')['status']
    assert not git(repo, 'for-each-ref', 'refs/agenticket')

    # A conflict in code must roll back our private index, even with dirty
    # published ticket records. The base is still available for new workers.
    cli(tree, 'publish', fresh, '--push')
    git(other, 'pull', '--ff-only')
    newer = commit(other, 'changed upstream')
    (repo / 'feature').write_text('local edit')
    before = snapshot(repo)
    failure = cli(repo, 'sync', ok=False)
    assert 'behind' in failure['error'] and failure['base'] == newer, failure
    assert before == snapshot(repo)
    assert not (repo / '.git/index.lock').exists()
    git(repo, 'add', 'local')
    staged = snapshot(repo)
    assert 'staged' in cli(repo, 'sync', ok=False)['error']
    assert snapshot(repo) == staged
    git(repo, 'commit', '-qm', 'local work')
    divergent = snapshot(repo)
    assert 'diverged' in cli(repo, 'sync', ok=False)['error']
    assert snapshot(repo) == divergent
    assert 'diverged' in run(repo, BIN, 'swarm', '1', '--plain', '--once', '--worker',
                             str(base / 'worker'), ok=False).stderr
    assert cli(repo, 'show', fresh)['status'] == 'open'


WORKER = '''#!/bin/sh
set -eu
id=$(printf '%s' "$1" | cut -d' ' -f4 | tr -d .)
project=$PWD
tree=$AGENTICKET_WORKTREE
test "$(dirname "$tree")" = "$HOME/.worktrees/store"
mkdir -p "$(dirname "$tree")"
git worktree add -q -b "fix/$id" "$tree" HEAD
cd "$tree"
if [ "$(git rev-parse HEAD)" != "$AGENTICKET_BASE" ]; then
    if "$AGENTICKET_CLI" workspace "$id" --token "$AGENTICKET_CLAIM_TOKEN"; then exit 6; fi
    git merge --ff-only "$AGENTICKET_BASE"
fi
"$AGENTICKET_CLI" workspace "$id" --token "$AGENTICKET_CLAIM_TOKEN"
test "$(git rev-parse HEAD)" = "$AGENTICKET_BASE"
echo "$id $(cat feature)" >> "$project/../observations"
echo "$id" > feature
git commit -qam "Implement $id"
"$AGENTICKET_CLI" push shared HEAD:release
"$AGENTICKET_CLI" done "$id" --token "$AGENTICKET_CLAIM_TOKEN"
"$AGENTICKET_CLI" publish "$id" --push
git branch --set-upstream-to=shared/release
git merge-base --is-ancestor HEAD '@{upstream}'
test -z "$(git status --porcelain)"
cd "$project"
git worktree remove "$tree"
git branch -d "fix/$id"
'''


def test_dispatch(base, dirty):
    repo, other, first = checkout(base)
    next_id = add(repo, 'Second', first)
    tip = commit(other, 'landed')
    if dirty:
        (repo / 'feature').write_text('conflicting edit')
    old = git(repo, 'rev-parse', 'HEAD')
    result = run(repo, BIN, 'swarm', '1', '--plain', '--once', '--worker', str(base / 'worker'))
    assert ('behind shared/release' if dirty else 'advanced to shared/release') in result.stderr
    assert (base / 'observations').read_text().splitlines() == [first + ' landed', next_id + ' ' + first]
    assert cli(repo, 'show', next_id)['status'] == 'done'
    assert git(repo, 'show', 'shared/release:feature') == next_id
    assert git(repo, 'worktree', 'list', '--porcelain').count('worktree ') == 1
    assert not list((base / '.worktrees/store').iterdir())
    assert git(repo, 'diff', '--cached') == ''
    if dirty:
        assert git(repo, 'rev-parse', 'HEAD') == old and (repo / 'feature').read_text() == 'conflicting edit'
    else:
        assert git(repo, 'rev-parse', 'HEAD') == git(repo, 'rev-parse', 'shared/release') != tip
        assert git(repo, 'status', '--porcelain') == ''


def test_launch_dependencies(base):
    repo, other, first = checkout(base)
    test = cli(other, 'add', '--title', 'Check the release', '--type', 'test', '--depends-on', '')['id']
    # A ready test would be dispatched too. Use an unresolved cancelled
    # prerequisite so a clean upstream revision can resolve it later.
    cli(other, 'cancel', test, '--note', 'Waiting on a replacement')
    cli(other, 'update', first, '--depends-on', test)
    git(other, 'add', '.tickets', 'TICKETS.md')
    blocked = commit(other, 'gated')
    swarm = (BIN, 'swarm', '3', '--plain', '--once', '--worker', str(base / 'worker'))
    # Inspection is local. Launch must refresh before deciding whether work exists.
    before = snapshot(repo)
    assert '1 ready' in run(repo, BIN, 'swarm', '--explain').stdout
    assert snapshot(repo) == before
    err = run(repo, *swarm, ok=False).stderr
    assert 'cannot start' in err and first in err and test in err and 'cancelled' in err
    assert git(repo, 'rev-parse', 'HEAD') == blocked and not (base / 'observations').exists()
    assert not any('claimed' in line for line in cli(repo, 'show', first)['log'])
    cli(other, 'reopen', test)
    cli(other, 'done', test, '--note', 'Release checked')
    git(other, 'add', '.tickets', 'TICKETS.md')
    commit(other, 'ungated')
    assert '0 ready' in run(repo, BIN, 'swarm', '--explain').stdout
    run(repo, *swarm)
    assert (base / 'observations').read_text().splitlines() == [first + ' ungated']
    assert cli(repo, 'show', first)['status'] == 'done'


def test_conflicts(base):
    repo, other, tid = checkout(base)
    cli(repo, 'comment', tid, 'local history')
    cli(other, 'comment', tid, 'independent history')
    tip = cli(other, 'publish', tid, '--push')['commit']
    before = snapshot(repo)
    conflict = cli(repo, 'sync', ok=False)
    assert 'ticket changes' in conflict['error'] and conflict['base'] == tip
    assert snapshot(repo) == before


def test_protected_files(base):
    repo, other, tid = checkout(base)
    # A worker's claim can be tracked and clean. Do not lose that lease.
    token = cli(repo, 'claim', tid)['claim_token']
    git(repo, 'add', '.')
    git(repo, 'commit', '-qm', 'claimed')
    git(repo, 'push', '-q', 'shared', 'HEAD:release')
    git(other, 'pull', '--ff-only')
    cli(other, 'comment', tid, 'remote comment')
    cli(other, 'publish', tid, '--push')
    before = snapshot(repo)
    assert 'ticket changes' in cli(repo, 'sync', ok=False)['error']
    assert snapshot(repo) == before
    cli(repo, 'heartbeat', tid, '--token', token)


def test_untracked(base):
    repo, other, _ = checkout(base)
    (repo / 'output').write_text('local only')
    (repo / '.git/info/exclude').write_text('/output\n')
    (other / 'output').write_text('upstream')
    git(other, 'add', 'output')
    commit(other, 'new file')
    before = snapshot(repo)
    assert 'refused' in cli(repo, 'sync', ok=False)['error']
    assert snapshot(repo) == before and (repo / 'output').read_text() == 'local only'


def test_unavailable(base):
    repo, other, tid = checkout(base)
    git(repo, 'remote', 'set-url', 'shared', str(base / 'missing'))
    before = snapshot(repo)
    assert 'fetch failed' in cli(repo, 'sync', ok=False)['error']
    assert 'fetch failed' in run(repo, BIN, 'swarm', '1', '--once', '--plain',
                                 '--worker', str(base / 'worker'), ok=False).stderr
    assert snapshot(repo) == before and not (base / 'observations').exists()
    git(repo, 'remote', 'set-url', 'shared', str(base / 'server'))
    git(repo, 'commit', '--allow-empty', '-qm', 'local feature')
    head = git(repo, 'rev-parse', 'HEAD')
    ahead = cli(repo, 'sync')
    assert ahead['base'] == head and 'ahead' in ahead['status']
    git(repo, 'switch', '--detach')
    assert cli(repo, 'sync')['base'] == head and git(repo, 'branch', '--show-current') == ''


if __name__ == '__main__':
    for key in ('AGENTICKET_DIR', 'AGENTICKET_BASE', 'AGENTICKET_CLAIM_TOKEN'):
        os.environ.pop(key, None)
    for role in ('AUTHOR', 'COMMITTER'):
        os.environ[f'GIT_{role}_NAME'] = 'Sync Test'
        os.environ[f'GIT_{role}_EMAIL'] = 'sync@example.invalid'
    tests = (test_checkout, test_unavailable, test_launch_dependencies, test_conflicts, test_protected_files,
             test_untracked, lambda p: test_dispatch(p, False), lambda p: test_dispatch(p, True))
    if sys.argv[2:]:
        named = {test.__name__: test for test in tests if test.__name__.startswith('test_')}
        tests = [named[name] for name in sys.argv[2:]]
    for test in tests:
        with tempfile.TemporaryDirectory(prefix='agenticket sync ') as tmp:
            base = Path(tmp)
            os.environ['HOME'] = str(base)
            worker = base / 'worker'
            worker.write_text(WORKER)
            worker.chmod(0o755)
            test(base)
    print('Checkout synchronization tests passed')
