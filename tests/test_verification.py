"""Exercise all three worker queues in a local repository, without model calls."""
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
if ticket['type'] == 'test':
    assert 'Test worker.' in prompt and 'Implement every requirement' not in prompt
    assert 'Never add a shell timeout or tool deadline' in prompt
    assert 'background jobs' in prompt and 'actual exit status' in prompt
    assert 'stall detection, operation timeouts and performance assertions' in prompt
    assert 'retry an unchanged failure' in prompt and 'release --blocked' in prompt
    assert ('Isolated queue.' in prompt) == ('isolated' in ticket['tags'])
    assert ('Ordinary queue.' in prompt) == ('isolated' not in ticket['tags'])
    extra = []
    if ticket['title'].startswith('parallel'):
        Path('ready-' + tid).touch()
        limit = time.monotonic() + 8
        while len(list(Path.cwd().glob('ready-*'))) < 2:
            assert time.monotonic() < limit, 'the two test workers never overlapped'
            time.sleep(.025)
else:
    assert 'Coding worker.' in prompt and 'Do not run tests' in prompt
    assert 'background jobs' not in prompt
    check = subprocess.check_output([cli, 'add', '--type', 'test', '--title', 'Smoke check',
        '--body', 'On abc123 run check.sh and expect green', '--depends-on', tid], text=True).strip()
    extra = ['--test-ticket', check]
subprocess.run([cli, 'done', tid, '--token', token, '--note', 'abc123 fixture',
                '--implemented', '1=fixture evidence', *extra], check=True)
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
    assert '--test' in help_text and '--isolated' in help_text
    run(*swarm, '--test=yes', status=2)
    run(*swarm, '--isolated', status=2)
    run(*swarm, '--test', '--isolated=yes', status=2)
    first, second = [add('parallel ' + name, 'test') for name in ('one', 'two')]
    change = add('Fix failing smoke test', 'bug')
    run(binary, 'update', change, '--add-tag', 'test,isolated')
    run(binary, 'update', first, '--add-tag', 'performance,isolated-example')
    dedicated = add('Dedicated measurement', 'test')
    reserved = add('Wait for a build', 'test', change)
    for check in (dedicated, reserved):
        run(binary, 'update', check, '--add-tag', 'isolated')
    isolated = ('--type', 'test', '--tag', 'isolated')
    pending = add('blocked', 'test', change)
    assert [t['id'] for t in cli('list', '--available', *isolated)] == [dedicated]
    assert len(cli('list', '--type', 'test')) == 5
    assert [t['id'] for t in cli('list', '--available')] == [change]
    assert {t['id'] for t in cli('list', '--available', '--type', 'test')} == {first, second}
    run(*swarm, '--test')
    assert {p.name[8:] for p in Path.cwd().glob('started-*')} == {first, second}
    assert cli('show', pending)['status'] == cli('show', change)['status'] == 'open'
    run(binary, 'claim', '--next', '--type', 'test', status=2)
    run(*swarm, '--isolated', '--test')
    assert cli('show', dedicated)['status'] == 'done'
    assert cli('show', reserved)['status'] == 'open'
    assert cli('show', change)['status'] == 'open'
    run(*swarm)
    assert cli('show', change)['status'] == 'done'
    assert cli('show', reserved)['status'] == 'open'
    todo = cli('list', '--available', '--type', 'test')
    assert len(todo) == 2 and all(t['depends_on'] == [change] for t in todo)
    assert 'tests NOT RUN, pending tk-' in cli('show', change)['log'][-1]
    run(binary, 'claim', '--next', status=2)
    run(*swarm, '--test', '--isolated')
    assert cli('show', reserved)['status'] == 'done'
    assert len(cli('list', '--available', '--type', 'test')) == 2
    run(*swarm, '--test')
    assert not cli('list')

    pinned = add('Manual isolation', 'test')
    run(binary, 'update', pinned, '--add-tag', 'isolated')
    manual = cli('claim', '--next', *isolated)
    assert manual['id'] == pinned
    run(binary, 'update', pinned, '--rm-tag', 'isolated', status=1)
    run(binary, 'done', pinned, '--token', manual['claim_token'],
        '--note', 'Fixture checked', '--implemented', '1=manual queue selection')

    parent = add('parent')
    claim = cli('claim', '--next')
    assert claim['id'] == parent
    run(binary, 'update', parent, '--type', 'test', status=1)
    finish = (binary, 'done', parent, '--token', claim['claim_token'],
              '--note', 'abc123', '--implemented', '1=source and regression')
    run(*finish, status=1)
    for wrong in (add('other', 'test'), add('wrong type', 'bug', parent),
                  add('empty', 'test', parent, ''), add('blank', 'test', parent, '  '), first):
        run(*finish, '--test-ticket', wrong, status=1)
    assert cli('show', parent)['status'] == 'in_progress'
    linked = add('check parent', 'test', parent)
    run(binary, 'claim', linked, status=1)
    run(*finish, '--test-ticket', linked)
    check = cli('claim', linked)
    run(binary, 'update', linked, '--add-tag', 'isolated', status=1)
    repair = add('repair', 'bug')
    run(binary, 'update', linked, '--depends-on', parent + ',' + repair)
    run(binary, 'done', linked, '--token', check['claim_token'], '--note', 'blocked',
        '--implemented', '1=not yet', status=1)
    assert cli('show', linked)['status'] == 'in_progress'


with tempfile.TemporaryDirectory() as tmp:
    for key in list(os.environ):
        if key.startswith('AGENTICKET_'):
            del os.environ[key]
    os.environ['HOME'] = tmp
    os.chdir(tmp)
    verify()
print('Coding, ordinary and isolated routing, parallel execution, dependencies and pending evidence passed')
