#!/usr/bin/env python3
"""Push a branch to every push URL of a remote under one lock, fast-forward only."""
import fcntl
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time

BIN = str(Path(sys.argv[1]).resolve())
SLOW_HOOK = '''#!/bin/sh
while read old new ref; do
    case "$(git log -1 --format=%s "$new" 2>/dev/null)" in
    *slow*) : > "{mark}"; sleep 1.5 ;;
    esac
done
exit 0
'''
RANDOM_HOOK = '''#!/bin/sh
cat > /dev/null
ms=$(( $(od -An -N1 -tu1 /dev/urandom) * 200 / 255 ))
sleep "0.$(printf %03d "$ms")"
exit 0
'''


def run(cwd, *args, ok=True, env=None):
    p = subprocess.run(args, cwd=cwd, text=True, stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE, env=env)
    if ok is True:
        assert p.returncode == 0, (args, p.returncode, p.stdout, p.stderr)
    elif ok is False:
        assert p.returncode != 0, (args, p.stdout, p.stderr)
    return p


def git(cwd, *args):
    return run(cwd, 'git', *args).stdout


def parse(p, ok):
    """One JSON object: on stdout when ok, on stderr otherwise."""
    if ok:
        assert p.returncode == 0 and p.stderr == '', (p.returncode, p.stdout, p.stderr)
        return json.loads(p.stdout)
    assert p.returncode == 1 and p.stdout == '', (p.returncode, p.stdout, p.stderr)
    return json.loads(p.stderr)


def push(cwd, *args, ok=True):
    result = parse(run(cwd, BIN, 'push', *args, '--json', ok=None), ok)
    assert result['ok'] == ok, result
    repo = args[args.index('-C') + 1] if '-C' in args else cwd
    assert git(repo, 'for-each-ref', 'refs/agenticket') == ''
    return result


def tip(server, branch='main'):
    p = run(server, 'git', 'rev-parse', '--verify', '--quiet', f'refs/heads/{branch}', ok=None)
    return p.stdout.strip() or None


def head(repo, rev='HEAD'):
    return git(repo, 'rev-parse', rev).strip()


def servers(tmp, tag, hook=None):
    pair = []
    for name in ('a', 'b'):
        path = tmp / f'{tag}-{name}.git'
        git(tmp, 'init', '-q', '--bare', '-b', 'main', str(path))
        pair.append(path)
    if hook:
        target = pair[1] / 'hooks' / 'pre-receive'
        target.write_text(hook)
        target.chmod(0o755)
    return pair


def configure(path):
    git(path, 'config', 'user.name', 'Push User')
    git(path, 'config', 'user.email', 'push@example.invalid')
    git(path, 'config', 'gc.auto', '0')
    git(path, 'config', 'maintenance.auto', 'false')
    return path


def clone(tmp, name, a, b=None):
    """origin fetches from A and pushes to A and B."""
    path = tmp / name
    git(tmp, 'clone', '-q', str(a), str(path))
    configure(path)
    git(path, 'symbolic-ref', 'HEAD', 'refs/heads/main')
    if b:
        git(path, 'remote', 'set-url', '--add', '--push', 'origin', str(a))
        git(path, 'remote', 'set-url', '--add', '--push', 'origin', str(b))
    return path


def commit(repo, subject, name=None):
    name = name or subject.replace(' ', '-')
    (repo / f'{name}.txt').write_text(subject + '\n')
    git(repo, 'add', f'{name}.txt')
    git(repo, 'commit', '-qm', subject)
    return head(repo)


def results(result):
    return [u['result'] for u in result['urls']]


def seed(tmp, tag, hook=None):
    a, b = servers(tmp, tag, hook)
    repo = clone(tmp, f'{tag}-repo', a, b)
    base = commit(repo, 'base')
    push(repo, 'origin', 'HEAD:main')
    assert tip(a) == tip(b) == base
    return a, b, repo, base


def test_basic(tmp):
    a, b = servers(tmp, 'basic')
    repo = clone(tmp, 'basic-repo', a, b)
    c = commit(repo, 'first')
    result = push(repo, 'origin', 'HEAD:main')
    assert result['pushed'] and not result['up_to_date'] and not result['behind'], result
    assert result['target'] == 'origin/main' and result['commit'] == c and result['tip'] is None, result
    assert results(result) == ['pushed', 'pushed'] and result['failed_urls'] == [], result
    assert [u['url'] for u in result['urls']] == [str(a), str(b)], result
    assert [u['after'] for u in result['urls']] == [c, c], result
    assert isinstance(result['lock_wait_ms'], int) and not result['diverged'], result
    assert tip(a) == tip(b) == head(repo, 'origin/main') == c
    lock = Path(git(repo, 'rev-parse', '--path-format=absolute', '--git-common-dir').strip())
    assert (lock / 'agenticket-push.lock').exists()

    again = push(repo, 'origin', 'HEAD:main')
    assert again['up_to_date'] and not again['pushed'] and again['tip'] == c, again
    assert results(again) == ['up_to_date', 'up_to_date'], again

    # The default source is the local branch of that name; refs/heads/ is accepted.
    c2 = commit(repo, 'second')
    result = push(repo, 'origin', 'refs/heads/main')
    assert result['pushed'] and result['commit'] == c2 and tip(a) == tip(b) == c2, result

    text = run(repo, BIN, 'push', 'origin', 'main').stdout
    assert text == f'origin/main is already at {c2[:7]} on all 2 push URLs\n', text
    c3 = commit(repo, 'third')
    text = run(repo, BIN, 'push', 'origin', 'HEAD:main').stdout
    assert text == f'Pushed {c3[:7]} to origin/main (2 push URLs)\n', text


def test_behind(tmp):
    a, b, repo, base = seed(tmp, 'behind')
    other = clone(tmp, 'behind-other', a, b)
    newer = commit(other, 'newer')
    push(other, 'origin', 'HEAD:main')
    mine = commit(repo, 'mine')
    result = push(repo, 'origin', 'HEAD:main', ok=False)
    assert result['behind'] and not result['pushed'] and result['tip'] == newer, result
    assert results(result) == ['not_pushed', 'not_pushed'], result
    assert result['failed_urls'] == [str(a), str(b)], result
    assert 'rebase' in result['error'] and 'origin/main' in result['error'], result
    assert tip(a) == tip(b) == newer and head(repo, 'origin/main') == newer
    text = run(repo, BIN, 'push', 'origin', 'HEAD:main', ok=False).stderr
    assert newer[:7] in text and 'git rebase origin/main' in text, text
    git(repo, 'rebase', '-q', 'origin/main')
    result = push(repo, 'origin', 'HEAD:main')
    assert result['pushed'] and head(repo) != mine and tip(a) == tip(b) == head(repo), result
    assert head(repo, 'HEAD^') == newer


def test_lagging(tmp):
    a, b, repo, base = seed(tmp, 'lagging')
    ahead = commit(repo, 'only on a')
    git(repo, 'push', '-q', str(a), 'HEAD:main')
    assert tip(a) == ahead and tip(b) == base
    c = commit(repo, 'on top of a')
    result = push(repo, 'origin', 'HEAD:main')
    assert result['tip'] == ahead and results(result) == ['pushed', 'pushed'], result
    assert [u['before'] for u in result['urls']] == [ahead, base], result
    assert tip(a) == tip(b) == c


def test_lagging_and_behind(tmp):
    a, b, repo, base = seed(tmp, 'catchup')
    other = clone(tmp, 'catchup-other', a)
    ahead = commit(other, 'ahead on a')
    git(other, 'push', '-q', 'origin', 'HEAD:main')
    c = commit(repo, 'on the old tip')
    result = push(repo, 'origin', 'HEAD:main', ok=False)
    assert result['behind'] and result['tip'] == ahead and not result['pushed'], result
    assert results(result) == ['not_pushed', 'caught_up'], result
    assert [u['after'] for u in result['urls']] == [ahead, ahead], result
    assert tip(a) == tip(b) == ahead and head(repo, 'origin/main') == ahead
    assert c not in (tip(a), tip(b))


def test_diverged(tmp):
    a, b = servers(tmp, 'diverged')
    repo = clone(tmp, 'diverged-repo', a, b)
    one = commit(repo, 'one')
    git(repo, 'push', '-q', str(a), 'HEAD:main')
    git(repo, 'switch', '-q', '--orphan', 'other')
    two = commit(repo, 'two')
    git(repo, 'push', '-q', str(b), 'HEAD:main')
    git(repo, 'switch', '-q', 'main')
    three = commit(repo, 'three')
    result = push(repo, 'origin', 'HEAD:main', ok=False)
    assert result['diverged'] and not result['pushed'] and not result['behind'], result
    assert result['tip'] is None and results(result) == ['not_pushed', 'not_pushed'], result
    assert str(a) in result['error'] and str(b) in result['error'], result
    assert one[:7] in result['error'] and two[:7] in result['error'], result
    assert 'by hand' in result['error'], result
    assert tip(a) == one and tip(b) == two and three not in (tip(a), tip(b))


def test_unreachable(tmp):
    a, b = servers(tmp, 'unreachable')
    missing = tmp / 'missing.git'
    repo = clone(tmp, 'unreachable-repo', a, missing)
    c = commit(repo, 'first')
    result = push(repo, 'origin', 'HEAD:main', ok=False)
    assert results(result) == ['pushed', 'unreachable'], result
    assert result['failed_urls'] == [str(missing)] and result['pushed'], result
    assert str(missing) in result['error'], result
    assert tip(a) == c and head(repo, 'origin/main') == c


def test_cli(tmp):
    a, b, repo, base = seed(tmp, 'cli')
    p = run(repo, BIN, 'push', 'origin', '+HEAD:main', '--json', ok=False)
    error = parse(p, False)
    assert set(error) == {'ok', 'error'} and 'never forces' in error['error'], error
    for args in ((), ('origin',), ('origin', 'HEAD:main', 'extra'), ('origin', ':main'),
                 ('origin', 'HEAD:refs/tags/v1'), ('origin', 'nonexistent:main'),
                 ('origin', 'HEAD:bad..name'), ('origin', 'HEAD:main', '--wait', 'soon')):
        p = run(repo, BIN, 'push', *args, '--json', ok=False)
        assert p.returncode == 1 and set(json.loads(p.stderr)) == {'ok', 'error'}, (args, p.stderr)
    help_text = run(repo, BIN, 'push', '--help').stdout
    assert '--install-hook' in help_text and 'never forced' in help_text, help_text
    assert 'push ' in run(repo, BIN, '--help').stdout

    # A branch missing on every server is created on all of them.
    result = push(repo, 'origin', 'HEAD:feature')
    assert result['tip'] is None and results(result) == ['pushed', 'pushed'], result
    assert tip(a, 'feature') == tip(b, 'feature') == base
    assert head(repo, 'origin/feature') == base

    # A plain URL is one push URL without a tracking ref; -C runs elsewhere.
    c = commit(repo, 'by url')
    third = tmp / 'cli-c.git'
    git(tmp, 'init', '-q', '--bare', '-b', 'main', str(third))
    result = push(tmp, '-C', str(repo), str(third), 'HEAD:main')
    assert result['target'] == f'{third}/main' and results(result) == ['pushed'], result
    assert tip(third) == c and tip(a) == tip(b) == base and head(repo, 'origin/main') == base
    result = push(tmp, '-C', str(repo), 'origin', 'HEAD:main')
    assert results(result) == ['pushed', 'pushed'] and tip(a) == tip(b) == c, result

    # A held lock makes the push wait, then fail naming the holder.
    common = Path(git(repo, 'rev-parse', '--path-format=absolute', '--git-common-dir').strip())
    with open(common / 'agenticket-push.lock', 'a+') as held:
        fcntl.lockf(held, fcntl.LOCK_EX | fcntl.LOCK_NB)
        started = time.monotonic()
        result = push(repo, 'origin', 'HEAD:main', '--wait', '0.4', ok=False)
        assert time.monotonic() - started >= 0.4
        assert f'held by pid {os.getpid()}' in result['error'], result
        assert result['lock_wait_ms'] >= 400, result
        fcntl.lockf(held, fcntl.LOCK_UN)
    push(repo, 'origin', 'HEAD:main')


def race(tmp, tag, command):
    """W1 pushes 'slow 1'; W2 pushes 'fast 2' while B's hook stalls W1's push."""
    mark = tmp / f'{tag}.slow'
    a, b, repo, base = seed(tmp, tag, SLOW_HOOK.format(mark=mark))
    trees = []
    for k, subject in ((1, 'slow 1'), (2, 'fast 2')):
        tree = tmp / f'{tag}-w{k}'
        git(repo, 'worktree', 'add', '-q', '-b', f'w{k}', str(tree), 'origin/main')
        trees.append((tree, commit(tree, subject, f'w{k}')))
    (w1, c1), (w2, c2) = trees
    first = subprocess.Popen(command, cwd=w1, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    deadline = time.monotonic() + 30
    while not mark.exists():
        assert time.monotonic() < deadline and first.poll() is None, first.communicate()
        time.sleep(0.01)
    time.sleep(0.1)
    second = subprocess.Popen(command, cwd=w2, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    out1, err1 = first.communicate(timeout=60)
    out2, err2 = second.communicate(timeout=60)
    return a, b, (w1, c1, first.returncode, out1, err1), (w2, c2, second.returncode, out2, err2)


def test_race(tmp):
    # Plain git push: each pusher wins a different server.
    a, b, one, two = race(tmp, 'plain', ['git', 'push', '-q', 'origin', 'HEAD:main'])
    assert tip(a) == one[1] and tip(b) == two[1], (tip(a), tip(b), one, two)

    # agenticket push: the second pusher waits, then finds itself behind.
    a, b, one, two = race(tmp, 'locked', [BIN, 'push', 'origin', 'HEAD:main', '--json'])
    assert one[2] == 0, one
    first = json.loads(one[3])
    assert first['pushed'] and results(first) == ['pushed', 'pushed'], first
    assert two[2] == 1 and two[3] == '', two
    second = json.loads(two[4])
    assert second['behind'] and second['tip'] == one[1], second
    assert second['lock_wait_ms'] >= 800, second
    assert tip(a) == tip(b) == one[1]
    w2 = two[0]
    git(w2, 'rebase', '-q', 'origin/main')
    result = push(w2, 'origin', 'HEAD:main')
    assert result['pushed'] and tip(a) == tip(b) == head(w2), result
    assert head(w2, 'HEAD^') == one[1]


def test_stress(tmp):
    a, b = servers(tmp, 'stress')
    for server in (a, b):
        hook = server / 'hooks' / 'pre-receive'
        hook.write_text(RANDOM_HOOK)
        hook.chmod(0o755)
    repo = clone(tmp, 'stress-repo', a, b)
    commit(repo, 'base')
    push(repo, 'origin', 'HEAD:main')
    errors = []

    def worker(k):
        try:
            tree = tmp / f'stress-w{k}'
            for j in range(5):
                commit(tree, f'worker {k} change {j}', f'w{k}-{j}')
                for _ in range(100):
                    p = run(tree, BIN, 'push', 'origin', 'HEAD:main', '--json', ok=None)
                    if p.returncode == 0:
                        break
                    result = json.loads(p.stderr)
                    assert result['behind'] and not result['diverged'], result
                    git(tree, 'rebase', '-q', 'origin/main')
                else:
                    raise AssertionError(f'worker {k} never pushed change {j}')
        except Exception as exc:  # reported by the main thread
            errors.append(exc)

    for k in range(4):
        git(repo, 'worktree', 'add', '-q', '-b', f'stress{k}', str(tmp / f'stress-w{k}'), 'origin/main')
    started = time.monotonic()
    threads = [threading.Thread(target=worker, args=(k,)) for k in range(4)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    assert not errors, errors
    assert time.monotonic() - started < 90
    assert tip(a) == tip(b)
    files = set(git(a, 'ls-tree', '--name-only', 'main').split())
    subjects = git(a, 'log', '--format=%s', 'main').splitlines()
    for k in range(4):
        for j in range(5):
            assert f'w{k}-{j}.txt' in files, (k, j, files)
            assert subjects.count(f'worker {k} change {j}') == 1, subjects
    assert len(subjects) == 21, subjects


def test_guard_hook(tmp):
    a, b, repo, base = seed(tmp, 'guard')
    result = parse(run(repo, BIN, 'push', '--install-hook', '--json'), True)
    hook = Path(git(repo, 'rev-parse', '--path-format=absolute', '--git-path', 'hooks').strip()) / 'pre-push'
    assert result == {'ok': True, 'hook': str(hook), 'branches': ['main']}, result
    assert hook.stat().st_mode & 0o777 == 0o755
    assert '# agenticket push guard\n' in hook.read_text()

    commit(repo, 'guarded')
    p = run(repo, 'git', 'push', 'origin', 'HEAD:main', ok=False)
    assert 'agenticket push origin HEAD:main' in p.stderr, p.stderr
    assert tip(a) == tip(b) == base
    result = push(repo, 'origin', 'HEAD:main')
    assert result['pushed'] and tip(a) == tip(b) == head(repo), result
    git(repo, 'push', '-q', 'origin', 'HEAD:topic')
    assert tip(a, 'topic') == tip(b, 'topic') == head(repo)

    # A linked worktree shares the hook; reinstalling updates the branch list.
    tree = tmp / 'guard-tree'
    git(repo, 'worktree', 'add', '-q', '-b', 'tree', str(tree), 'HEAD')
    result = parse(run(tree, BIN, 'push', '--install-hook', '--branch', 'main', '--branch',
                       'refs/heads/release', '--json'), True)
    assert result == {'ok': True, 'hook': str(hook), 'branches': ['main', 'release']}, result
    content = hook.read_text()
    parse(run(tree, BIN, 'push', '--install-hook', '--branch', 'main', '--branch', 'release', '--json'), True)
    assert hook.read_text() == content
    p = run(tree, 'git', 'push', 'origin', 'HEAD:release', ok=False)
    assert 'agenticket push origin HEAD:release' in p.stderr, p.stderr
    git(tree, 'push', '-q', 'origin', 'HEAD:topic')
    text = run(repo, BIN, 'push', '--install-hook').stdout
    assert str(hook) in text, text
    assert parse(run(repo, BIN, 'push', '--install-hook', '--branch', 'bad..name', '--json', ok=None),
                 False)['error'].startswith('invalid branch')

    # A foreign pre-push hook is never overwritten.
    other = clone(tmp, 'guard-foreign', a, b)
    foreign = other / '.git' / 'hooks' / 'pre-push'
    foreign.write_text('#!/bin/sh\nexit 0\n')
    foreign.chmod(0o755)
    failure = parse(run(other, BIN, 'push', '--install-hook', '--json', ok=None), False)
    assert str(foreign) in failure['error'], failure
    assert foreign.read_text() == '#!/bin/sh\nexit 0\n'


def cli(cwd, *args):
    return json.loads(run(cwd, BIN, *args, '--json').stdout)


def publish(cwd, *args, ok=True):
    return parse(run(cwd, BIN, 'publish', *args, '--json', ok=None), ok)


def test_publish(tmp):
    a, b = servers(tmp, 'publish')
    store = clone(tmp, 'publish-store', a, b)
    tid = cli(store, 'add', '--title', 'Publish across URLs', '--depends-on', '')['id']
    git(store, 'add', '-A')
    git(store, 'commit', '-qm', 'seed tickets')
    push(store, 'origin', 'HEAD:main')

    # B is ahead of A: publish builds on B's tip and brings A along.
    other = clone(tmp, 'publish-other', a)
    ahead = commit(other, 'ahead on b')
    git(other, 'push', '-q', str(b), 'HEAD:main')
    token = cli(store, 'claim', tid, '--by', 'worker')['claim_token']
    cli(store, 'done', tid, '--by', 'worker', '--token', token)
    result = publish(store, tid, '--onto', 'origin/main', '--push')
    assert result['ok'] and result['pushed'] and result['tip'] == ahead, result
    assert result['failed_urls'] == [] and result['attempts'] == 1, result
    assert tip(a) == tip(b) == result['commit']
    assert git(a, 'rev-parse', f'{result["commit"]}^').strip() == ahead
    assert git(store, 'for-each-ref', 'refs/agenticket') == ''

    # Diverged servers: no commit, nothing pushed.
    published = result['commit']
    git(other, 'fetch', '-q', str(b), 'main')
    git(other, 'reset', '-q', '--hard', 'FETCH_HEAD')
    x = commit(other, 'only on a')
    git(other, 'push', '-q', str(a), 'HEAD:main')
    git(other, 'reset', '-q', '--hard', published)
    y = commit(other, 'only on b')
    git(other, 'push', '-q', str(b), 'HEAD:main')
    cli(store, 'comment', tid, 'after the split')
    failure = publish(store, tid, '--onto', 'origin/main', '--push', ok=False)
    assert 'diverged' in failure['error'] and failure['commit'] is None and not failure['pushed'], failure
    assert tip(a) == x and tip(b) == y


def main():
    with tempfile.TemporaryDirectory(prefix='agenticket push ') as tmp:
        tmp = Path(tmp)
        for test in (test_basic, test_behind, test_lagging, test_lagging_and_behind, test_diverged,
                     test_unreachable, test_cli, test_race, test_stress, test_guard_hook, test_publish):
            test(tmp)
    print('PASS: push to every push URL under one lock')


if __name__ == '__main__':
    os.environ.pop('AGENTICKET_DIR', None)
    os.environ.pop('AGENTICKET_AGENT', None)
    os.environ.pop('AGENTICKET_PUSH', None)
    for key in ('GIT_AUTHOR_NAME', 'GIT_AUTHOR_EMAIL', 'GIT_COMMITTER_NAME', 'GIT_COMMITTER_EMAIL'):
        os.environ.pop(key, None)
    main()
