"""Exercise one mixed queue and same-ticket completion in a local repository, without model calls."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

binary = str(Path(sys.argv[1]).resolve())


def run(*args, status=0):
    p = subprocess.run(args, text=True, capture_output=True, timeout=25)
    assert p.returncode == status, (args, p.returncode, p.stdout, p.stderr)
    return p.stdout.strip()


def cli(*args):
    return json.loads(run(binary, *args, '--json'))


def add(title, kind='task', depends='', body='Inspect the changed behavior.'):
    return run(binary, 'add', '--title', title, '--type', kind, '--body', body, '--depends-on', depends)


worker = r'''#!/usr/bin/env python3
import json, os, re, subprocess, sys, time
from pathlib import Path

prompt = sys.argv[-1]
tid = re.fullmatch(r'Work on ticket (tk-[a-f0-9]+)\.', prompt.splitlines()[0])[1]
cli = os.environ['AGENTICKET_CLI']
token = os.environ['AGENTICKET_CLAIM_TOKEN']
ticket = json.loads(subprocess.check_output([cli, 'show', tid, '--json']))
# Exclusive creation catches duplicate assignments across workers.
Path('started-' + tid).touch(exist_ok=False)
assert 'Test worker.' not in prompt and 'Coding worker.' not in prompt
assert '--test-ticket' not in prompt
if ticket['title'].startswith('parallel'):
    Path('ready-' + tid).touch()
    limit = time.monotonic() + 8
    while len(list(Path.cwd().glob('ready-*'))) < 2:
        assert time.monotonic() < limit, 'mixed assignments never overlapped'
        time.sleep(.025)
subprocess.run([cli, 'done', tid, '--token', token, '--note', 'abc123 fixture',
                '--implemented', '1=fixture evidence'], check=True)
'''


def verify():
    run('git', 'init', '-qb', 'main')
    run('git', '-c', 'user.name=Fixture', '-c', 'user.email=test@example.invalid',
        'commit', '-qm', 'Initial', '--allow-empty')
    Path('.agenticket-require-completion').touch()
    Path('.agenticket-defer-tests').touch()
    harness = Path('fixture').resolve()
    harness.write_text(worker)
    harness.chmod(0o755)
    swarm = (binary, 'swarm', '2', '--worker', str(harness), '--plain', '--once')
    help_text = run(binary, 'swarm', '--help')
    assert '--test' not in help_text and '--isolated' not in help_text
    for flag in ('--test', '--isolated', '--test=yes'):
        run(*swarm, flag, status=2)
    first = add('parallel change', 'bug')
    second = add('parallel check', 'test')
    run(binary, 'update', second, '--add-tag', 'isolated')
    follow = add('follow-up', 'task', first + ',' + second)
    plain = add('regular check', 'test', follow)
    ready = {first, second}
    assert {t['id'] for t in cli('list', '--available')} == ready
    assert [t['id'] for t in cli('list', '--available', '--type', 'test')] == [second]
    assert [t['id'] for t in cli('list', '--available', '--tag', 'isolated')] == [second]
    run(binary, 'claim', plain, status=1)
    run(*swarm)
    expected = ready | {follow, plain}
    assert {p.name[8:] for p in Path.cwd().glob('started-*')} == expected
    assert {t['id'] for t in cli('list', '--all')} == expected
    assert not cli('list')
    for key in expected:
        ticket = cli('show', key)
        assert ticket['status'] == 'done' and 'fixture evidence' in ticket['log'][-1]

    # A legacy marker or a type change must never require a second ticket.
    key = add('manual', 'test')
    run(binary, 'update', key, '--add-tag', 'isolated')
    claim = cli('claim', '--next')
    assert claim['id'] == key
    run(binary, 'update', key, '--type', 'task', '--rm-tag', 'isolated')
    finish = (binary, 'done', key, '--token', claim['claim_token'])
    run(*finish, status=1)
    finish += ('--note', 'abc123 smoke passed', '--implemented', '1=source and regression')
    run(*finish, '--test-ticket', first, status=1)
    repair = add('repair', 'bug')
    run(binary, 'update', key, '--depends-on', repair)
    run(*finish, status=1)
    assert cli('show', key)['status'] == 'in_progress'
    manual = cli('claim', '--next', '--type', 'bug')
    assert manual['id'] == repair
    run(binary, 'done', repair, '--token', manual['claim_token'], '--note', 'checked',
        '--implemented', '1=repair verified')
    run(*finish)
    assert 'pending' not in cli('show', key)['log'][-1]


with tempfile.TemporaryDirectory() as tmp:
    for key in list(os.environ):
        if key.startswith('AGENTICKET_'):
            del os.environ[key]
    os.environ['HOME'] = tmp
    os.chdir(tmp)
    verify()
print('Mixed dispatch, dependency order and same-ticket completion passed')
