#!/usr/bin/env python3
"""Publish ticket records onto an upstream branch without touching the store checkout."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

BIN = str(Path(sys.argv[1]).resolve())
GIT = shutil.which('git')


def run(cwd, *args, ok=True, env=None):
    p = subprocess.run(args, cwd=cwd, text=True, stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE, env=env)
    if ok:
        assert p.returncode == 0, (args, p.returncode, p.stdout, p.stderr)
    else:
        assert p.returncode != 0, (args, p.stdout, p.stderr)
    return p


def cli(cwd, *args):
    return json.loads(run(cwd, BIN, *args, '--json').stdout)


def publish(cwd, *args, ok=True, env=None):
    p = run(cwd, BIN, 'publish', *args, '--json', ok=ok, env=env)
    if ok:
        assert p.stderr == '', p.stderr
        return json.loads(p.stdout)
    assert p.returncode == 1 and p.stdout == '', (p.returncode, p.stdout)
    return json.loads(p.stderr)


def git(cwd, *args):
    return run(cwd, 'git', *args).stdout


def show(repo, rev, path):
    return git(repo, 'show', f'{rev}:{path}')


def clone(remote, path, name):
    git(remote.parent, 'clone', '-q', str(remote), str(path))
    git(path, 'config', 'user.name', name)
    git(path, 'config', 'user.email', f'{name.split()[0].lower()}@example.invalid')
    return path


def new_ticket(repo, title, priority='medium'):
    return cli(repo, 'add', '--title', title, '--priority', priority, '--depends-on', '')['id']


def close(repo, tid):
    token = cli(repo, 'claim', tid, '--by', 'worker')['claim_token']
    cli(repo, 'done', tid, '--by', 'worker', '--token', token, '--note', 'finished')


def commit_all(repo, message):
    git(repo, 'add', '-A')
    git(repo, 'commit', '-qm', message)
    git(repo, 'push', '-q', 'origin', 'HEAD:main')


def snapshot(repo):
    """Everything publish must leave alone in the store checkout."""
    files = {}
    for path in sorted((repo / '.tickets').glob('*.md')) + [repo / 'TICKETS.md']:
        files[path.name] = path.read_bytes()
    return {
        'head': git(repo, 'rev-parse', 'HEAD'),
        'symbolic': git(repo, 'symbolic-ref', 'HEAD'),
        'branches': git(repo, 'for-each-ref', 'refs/heads'),
        'index': git(repo, 'ls-files', '--stage'),
        'status': git(repo, 'status', '--porcelain', '--untracked-files=all'),
        'files': files,
        'private': git(repo, 'for-each-ref', 'refs/agenticket'),
        'gitdir': sorted(p.name for p in (repo / '.git').iterdir() if 'publish' in p.name),
    }


def section(text, heading):
    part = text.split(f'## {heading}\n\n', 1)[1].split('\n## ', 1)[0]
    return [line for line in part.splitlines() if line.startswith('| [')]


def row(text, tid):
    rows = [line for line in text.splitlines() if line.startswith(f'| [{tid}]')]
    assert len(rows) == 1, (tid, text)
    return rows[0]


def changed(repo, commit):
    return git(repo, 'diff', '--name-only', f'{commit}^', commit).split()


def main():
    with tempfile.TemporaryDirectory(prefix='agenticket publish ') as tmp:
        tmp = Path(tmp)
        remote = tmp / 'remote.git'
        git(tmp, 'init', '-q', '--bare', '-b', 'main', str(remote))
        store = clone(remote, tmp / 'store', 'Store User')
        (store / 'code.txt').write_text('code\n')
        high = new_ticket(store, 'Closed high', 'high')
        low = new_ticket(store, 'Closed low', 'low')
        target = new_ticket(store, 'Publish me')
        other = new_ticket(store, 'Someone else edits me')
        for tid in (high, low):
            close(store, tid)
        commit_all(store, 'seed tickets')
        base = git(store, 'rev-parse', 'HEAD').strip()
        base_overview = show(store, base, 'TICKETS.md')

        # One closed ticket is published while another has unpublished store changes.
        close(store, target)
        cli(store, 'update', other, '--title', 'Unpublished retitle', '--priority', 'critical')
        before = snapshot(store)
        result = publish(store, target, '--push', '--author', 'Pub Lisher <pub@example.invalid>')
        assert result['ok'] and result['pushed'] and not result['already_published'], result
        assert result['ids'] == [target] and result['target'] == 'origin/main', result
        assert result['tip'] == base and result['attempts'] == 1 and result['failed_urls'] == [], result
        commit = result['commit']
        assert git(remote, 'rev-parse', 'main').strip() == commit
        assert git(remote, 'rev-parse', f'{commit}^').strip() == base
        assert changed(remote, commit) == [f'.tickets/{target}.md', 'TICKETS.md'], changed(remote, commit)
        assert show(remote, commit, f'.tickets/{target}.md') == (store / '.tickets' / f'{target}.md').read_text()
        assert show(remote, commit, f'.tickets/{other}.md') == show(remote, base, f'.tickets/{other}.md')
        overview = show(remote, commit, 'TICKETS.md')
        assert 'Unpublished retitle' not in overview, overview
        assert row(overview, other) == row(base_overview, other)
        assert row(overview, target) == row((store / 'TICKETS.md').read_text(), target)
        assert [r.split(']')[0][3:] for r in section(overview, 'Closed tickets')] == [high, target, low], overview
        assert [r for r in section(overview, 'Active tickets')] == [row(base_overview, other)], overview
        expected = [line for line in base_overview.splitlines() if f'[{target}]' not in line]
        assert [line for line in overview.splitlines() if f'[{target}]' not in line] == expected
        identity = git(remote, 'log', '-1', '--format=%an <%ae>|%cn <%ce>|%s|%b', commit).strip()
        assert identity == (f'Pub Lisher <pub@example.invalid>|Pub Lisher <pub@example.invalid>|'
                            f'chore(tickets): publish {target}|{target} (done): Publish me'), identity
        assert snapshot(store) == before
        assert 'Unpublished retitle' in (store / 'TICKETS.md').read_text()

        # A second publish finds the record in place and makes no commit.
        again = publish(store, target, '--push')
        assert again['already_published'] and not again['pushed'] and again['commit'] is None, again
        assert git(remote, 'rev-parse', 'main').strip() == commit

        # The store checkout is behind its upstream and the ticket file is untracked there.
        mate = clone(remote, tmp / 'mate', 'Mate User')
        (mate / 'code.txt').write_text('newer code\n')
        mate_ticket = new_ticket(mate, 'Filed by a teammate', 'critical')
        commit_all(mate, 'teammate work')
        mate_tip = git(mate, 'rev-parse', 'HEAD').strip()
        fresh = new_ticket(store, 'Filed after the checkout fell behind', 'low')
        assert f'?? .tickets/{fresh}.md' in git(store, 'status', '--porcelain', '--untracked-files=all')
        before = snapshot(store)
        result = publish(store, f'{fresh},{target}', '--push')
        assert result['ok'] and result['pushed'] and result['ids'] == [fresh, target], result
        commit = result['commit']
        assert git(remote, 'rev-parse', f'{commit}^').strip() == mate_tip
        assert changed(remote, commit) == [f'.tickets/{fresh}.md', 'TICKETS.md'], changed(remote, commit)
        assert show(remote, commit, 'code.txt') == 'newer code\n'
        overview = show(remote, commit, 'TICKETS.md')
        assert row(overview, mate_ticket) == row(show(remote, mate_tip, 'TICKETS.md'), mate_ticket)
        assert [r.split(']')[0][3:] for r in section(overview, 'Active tickets')] == [mate_ticket, other, fresh]
        identity = git(remote, 'log', '-1', '--format=%an <%ae>|%cn <%ce>|%s', commit).strip()
        assert identity == (f'Store User <store@example.invalid>|Store User <store@example.invalid>|'
                            f'chore(tickets): publish {fresh}, {target}'), identity
        assert snapshot(store) == before
        assert publish(store, fresh, '--push')['already_published']

        # Publishing works from a sparse linked worktree.
        tree = tmp / 'sparse worker'
        git(store, 'worktree', 'add', '-q', '--no-checkout', '-b', 'agent/worker', str(tree), 'HEAD')
        git(tree, 'sparse-checkout', 'set', '--no-cone', '/*', '!/.tickets/', '!/TICKETS.md')
        git(tree, 'read-tree', '-mu', 'HEAD')
        assert not (tree / '.tickets').exists() and not (tree / 'TICKETS.md').exists()
        close(tree, fresh)
        before = snapshot(store)
        result = publish(tree, fresh, '--push', '--message', 'tickets: close the late ticket')
        assert result['ok'] and result['pushed'], result
        commit = result['commit']
        assert show(remote, commit, f'.tickets/{fresh}.md') == (store / '.tickets' / f'{fresh}.md').read_text()
        assert git(remote, 'log', '-1', '--format=%s', commit).strip() == 'tickets: close the late ticket'
        assert not (tree / '.tickets').exists() and not (tree / 'TICKETS.md').exists()
        assert git(tree, 'status', '--porcelain') == ''
        assert snapshot(store) == before

        # A concurrent remote change is fetched, rebuilt on and retried.
        racer = clone(remote, tmp / 'racer', 'Racer User')
        race_ticket = new_ticket(racer, 'Raced in', 'high')
        git(racer, 'add', '-A')
        git(racer, 'commit', '-qm', 'racing ticket')
        race_tip = git(racer, 'rev-parse', 'HEAD').strip()
        wrapper = tmp / 'bin'
        wrapper.mkdir()
        mark = tmp / 'raced'
        (wrapper / 'git').write_text(
            '#!/bin/sh\n'
            f'if [ "$1" = push ] && [ ! -e "{mark}" ]; then\n'
            f'  : > "{mark}"\n'
            f'  "{GIT}" -C "{racer}" push -q origin HEAD:main || exit 99\n'
            'fi\n'
            f'exec "{GIT}" "$@"\n')
        (wrapper / 'git').chmod(0o755)
        env = dict(os.environ, PATH=f'{wrapper}{os.pathsep}{os.environ["PATH"]}')
        cli(store, 'comment', target, 'post-close note')
        result = publish(store, target, '--push', env=env)
        assert mark.exists()
        assert result['ok'] and result['pushed'] and result['attempts'] == 2, result
        assert result['tip'] == race_tip and git(remote, 'rev-parse', 'main').strip() == result['commit']
        assert git(remote, 'rev-parse', f'{result["commit"]}^').strip() == race_tip
        overview = show(remote, 'main', 'TICKETS.md')
        assert row(overview, race_ticket) == row(show(remote, race_tip, 'TICKETS.md'), race_ticket)
        assert 'post-close note' in show(remote, 'main', f'.tickets/{target}.md')

        # Without --push the commit is only created and the push command printed.
        cli(store, 'comment', target, 'unpushed note')
        tip = git(remote, 'rev-parse', 'main').strip()
        result = publish(store, target)
        assert not result['pushed'] and result['commit'] and result['tip'] == tip, result
        assert result['push_command'].startswith('agenticket push -C '), result
        assert result['push_command'].endswith(f' origin {result["commit"]}:refs/heads/main'), result
        assert git(remote, 'rev-parse', 'main').strip() == tip
        text = run(store, BIN, 'publish', target).stdout
        assert 'not pushed' in text and 'Push it with: agenticket push -C' in text, text

        # A push URL that fails is reported in JSON and text.
        git(store, 'remote', 'set-url', '--add', '--push', 'origin', str(remote))
        git(store, 'remote', 'set-url', '--add', '--push', 'origin', str(tmp / 'missing.git'))
        failure = publish(store, target, '--push', ok=False)
        assert not failure['ok'] and not failure['pushed'] and failure['commit'], failure
        assert failure['failed_urls'] == [str(tmp / 'missing.git')], failure
        assert str(tmp / 'missing.git') in failure['error'], failure
        assert git(remote, 'rev-parse', 'main').strip() == failure['commit']
        cli(store, 'comment', target, 'note for the text report')
        p = run(store, BIN, 'publish', target, '--push', ok=False)
        assert 'missing.git' in p.stderr and 'the commit is' in p.stderr, p.stderr
        git(store, 'config', '--unset-all', 'remote.origin.pushurl')

        # Without an upstream publish fails with a structured error; --onto works.
        solo = clone(remote, tmp / 'solo', 'Solo User')
        git(solo, 'switch', '-q', '-c', 'solo')
        solo_ticket = new_ticket(solo, 'Solo ticket')
        failure = publish(solo, solo_ticket, '--push', ok=False)
        assert failure == {'ok': False, 'error': failure['error']} and '--onto' in failure['error'], failure
        failure = publish(solo, solo_ticket, '--onto', 'nowhere/main', ok=False)
        assert '--onto' in failure['error'], failure
        failure = publish(solo, 'tk-000000', '--onto', 'origin/main', ok=False)
        assert 'tk-000000' in failure['error'], failure
        failure = publish(solo, solo_ticket, '--author', 'nobody', ok=False)
        assert 'author' in failure['error'], failure
        result = publish(solo, solo_ticket, '--onto', 'origin/main', '--push')
        assert result['ok'] and result['pushed'] and result['target'] == 'origin/main', result
        assert solo_ticket in show(remote, 'main', 'TICKETS.md')
        assert git(solo, 'symbolic-ref', '--short', 'HEAD').strip() == 'solo'

        # A handwritten TICKETS.md upstream is never rewritten.
        hand = clone(remote, tmp / 'hand', 'Hand User')
        (hand / 'TICKETS.md').write_text('# Our tickets\n')
        git(hand, 'commit', '-qam', 'handwritten overview')
        git(hand, 'push', '-q', 'origin', 'HEAD:main')
        cli(solo, 'comment', solo_ticket, 'after the handwritten overview')
        failure = publish(solo, solo_ticket, '--onto', 'origin/main', '--push', ok=False)
        assert 'layout' in failure['error'] and failure['commit'] is None, failure
        assert show(remote, 'main', 'TICKETS.md') == '# Our tickets\n'
    print('PASS: publish ticket records onto the upstream branch')


if __name__ == '__main__':
    os.environ.pop('AGENTICKET_DIR', None)
    os.environ.pop('AGENTICKET_AGENT', None)
    for key in ('GIT_AUTHOR_NAME', 'GIT_AUTHOR_EMAIL', 'GIT_COMMITTER_NAME', 'GIT_COMMITTER_EMAIL'):
        os.environ.pop(key, None)
    main()
