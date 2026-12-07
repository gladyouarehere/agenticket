"""End-to-end tests with local harness executables. No model calls."""

import fcntl
import json
import os
from pathlib import Path
import re
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time
import unicodedata

BIN = str(Path(sys.argv[1]).resolve())


def run(cwd, *args, status=0):
    p = subprocess.run(args, cwd=cwd, stdin=subprocess.DEVNULL, capture_output=True,
                       text=True, timeout=30)
    assert p.returncode == status, (args, p.returncode, p.stdout, p.stderr)
    return p.stdout


def ticket(repo, title, depends=""):
    return run(repo, BIN, "add", "--title", title, "--depends-on", depends).strip()


def show(repo, tid):
    return json.loads(run(repo, BIN, "show", tid, "--json"))


FAKE = r'''#!/usr/bin/env python3
from pathlib import Path
import json, os, re, sys, time

prompt = sys.argv[-1]
tid = re.search(r"Implement only ticket (tk-[a-f0-9]+)", prompt)[1]
report = re.search(r"write (\.agenticket-result-\w+\.json)", prompt)[1]
title = prompt.split("Title: ", 1)[1].splitlines()[0]
events = Path(os.environ["EVENTS"])
def emit(kind):
    with events.open("a") as f:
        print(json.dumps([kind, tid, Path(sys.argv[0]).name, sys.argv[1:-1],
                          str(Path.cwd()), os.getpid()]), file=f)

assert Path.cwd().name == tid and not Path(".tickets").exists()
emit("start")
if "--output-format" in sys.argv and sys.argv[sys.argv.index("--output-format") + 1] == "stream-json":
    print(json.dumps({"type":"assistant", "message":{"content":[
        {"type":"thinking", "thinking":"internal-fixture"},
        {"type":"text", "text":"Checking the input."},
        {"type":"tool_use", "name":"Read", "input":{"file_path":"trails.csv"}}]}}), flush=True)
if title.startswith("hang"):
    deadline = time.monotonic() + 15
    while not (events.parent / "finish-worker").exists():
        assert time.monotonic() < deadline
        time.sleep(0.05)
if title == "needs predecessor":
    assert Path("first").read_text() == "first"
if "expected hint" in os.environ:
    assert os.environ["expected hint"] in prompt
if title.startswith("report "):
    if title == "report empty":
        data = {"summary": "Verified no change", "files": []}
    elif title == "report delete":
        Path("delete me").unlink()
        name = 'quoted "path" 🐝'
        Path(name).write_text("ok")
        data = {"summary": "Verified paths", "files": ["delete me", name]}
    elif title == "report malformed":
        Path(report).write_text('{"files":[]')
        sys.exit(0)
    elif title == "report symlink":
        Path(report).symlink_to("tracked.json")
        sys.exit(0)
    elif title == "report undeclared":
        Path("undeclared").write_text("keep for handoff")
        data = {"summary":"Unexpected change", "files":[]}
    elif title == "report branch":
        import subprocess
        subprocess.run(["git", "switch", "-qc", "unexpected"], check=True)
        data = {"summary":"Unexpected branch", "files":[]}
    else:
        data = {"summary":"Invalid path", "files":[title[len("report "):]]}
    Path(report).write_text(json.dumps(data))
    sys.exit(0)
name = "shared" if title.startswith("conflict") else title
Path(name).write_text(title)
time.sleep(0.35)
emit("end")
if title == "crash":
    sys.exit(7)
if title != "no report":
    Path(report).write_text(json.dumps({"summary": "checked " + title, "files": [name]}))
'''


def events():
    path = Path(os.environ["EVENTS"])
    return [json.loads(s) for s in path.read_text().splitlines()] if path.exists() else []


def repo_at(base, name):
    repo = base / name
    repo.mkdir()
    run(repo, "git", "init", "-qb", "main")
    run(repo, "git", "commit", "-qm", "Initial", "--allow-empty")
    return repo


def test_rotation(base):
    repo = repo_at(base, "with spaces")
    first = ticket(repo, "first")
    ids = {first, ticket(repo, "another"), ticket(repo, "third"),
           ticket(repo, "needs predecessor", first)}
    os.environ["expected hint"] = "keep $HOME literal; (check)"
    run(repo, BIN, "swarm", "2", "--once", "--codex", "gpt-6.2-sol:high", "--omp", "provider/m2:max",
        "--note", os.environ["expected hint"])
    del os.environ["expected hint"]
    active = set()
    peak = 0
    starts = []
    for kind, tid, name, args, tree, _ in events():
        if kind == "start":
            assert tid not in active and Path(tree).parent != repo
            active.add(tid)
            starts.append((name, args))
        else:
            active.remove(tid)
        peak = max(peak, len(active))
    assert peak == 2 and not active and len(starts) == len(ids)
    assert sorted(starts) == sorted([
        ("codex", ["exec", "--sandbox", "workspace-write", "--model", "gpt-6.2-sol",
                   "-c", 'model_reasoning_effort="high"']),
        ("omp", ["-p", "--model", "provider/m2", "--thinking", "max"])] * 2)
    assert all(show(repo, tid)["status"] == "done" for tid in ids)
    assert (repo / "needs predecessor").is_file()
    assert run(repo, "git", "worktree", "list", "--porcelain").count("worktree ") == 1
    run(repo, BIN, "swarm", "1", "--once")
    assert len(events()) == 8


def test_model_selection(base):
    repo = repo_at(base, "model selection")
    custom = str(base / "launcher")
    for n in range(7):
        ticket(repo, f"selection {n}")
    for invalid in (["--claude", "opus:ultra"], ["--codex", "m:"], ["--omp", ":high"],
                    ["--unknown"], ["--worker", "./missing"]):
        run(repo, BIN, "swarm", "1", "--once", *invalid, status=2)
    assert not events()
    run(repo, BIN, "swarm", "1", "--once", "--codex", "--omp", "provider/model:free",
        "--pi=provider/model:8b:high", "--claude", "sonnet:medium", "--claude", "opus",
        "--worker", custom + ":custom:model", "--worker", "pi:legacy:high", "--shuffle")
    started = [(name, args) for kind, _, name, args, _, _ in events() if kind == "start"]
    assert sorted(started) == sorted([
        ("codex", ["exec", "--sandbox", "workspace-write"]),
        ("omp", ["-p", "--model", "provider/model:free"]),
        ("pi", ["-p", "--model", "provider/model:8b", "--thinking", "high"]),
        ("claude", ["-p", "--model", "sonnet", "--effort", "medium"]),
        ("claude", ["-p", "--model", "opus"]),
        ("launcher", ["--model", "custom:model"]),
        ("pi", ["-p", "--model", "legacy:high"]),
    ])


def test_failures(base):
    repo = repo_at(base, "failures")
    bad = [ticket(repo, "crash"), ticket(repo, "no report")]
    good = ticket(repo, "healthy")
    held = ticket(repo, "held")
    run(repo, BIN, "claim", held, "--by", "another")
    blocked = ticket(repo, "blocked", bad[0])
    run(repo, BIN, "swarm", "2", "--once", "--pi", "--claude", status=1)
    assert show(repo, good)["status"] == "done"
    assert show(repo, held)["claimed_by"] == "another" and not show(repo, blocked)["available"]
    for tid in bad:
        info = show(repo, tid)
        assert info["status"] == "open" and info["workspace_branch"]
        assert not (repo / info["title"]).exists()
    previous = events()
    run(repo, BIN, "swarm", "2", "--once", status=1)
    assert events() == previous  # Interrupted worktrees need a handoff.
    run(repo, BIN, "swarm", "0", status=2)
    run(repo, BIN, "swarm", "1", "--worker", "unknown", status=2)


def test_merge_conflict(base):
    repo = repo_at(base, "conflict")
    ids = [ticket(repo, "conflict A"), ticket(repo, "conflict B")]
    run(repo, BIN, "swarm", "2", "--once", status=1)
    info = [show(repo, tid) for tid in ids]
    assert sorted(t["status"] for t in info) == ["done", "open"]
    assert run(repo, "git", "ls-files", "-u") == ""
    assert (repo / "shared").read_text() == next(t["title"] for t in info if t["status"] == "done")
    assert next(t["workspace_branch"] for t in info if t["status"] == "open")


def test_completion_reports(base):
    repo = repo_at(base, "reports")
    (repo / "delete me").touch()
    (repo / "local").write_text("original")
    (repo / "tracked.json").write_text('{"summary":"linked", "files":[]}')
    run(repo, "git", "add", ".")
    run(repo, "git", "commit", "-qm", "Prepare report fixtures")
    (repo / "local").write_text("local edits")
    good = [ticket(repo, "report " + t) for t in ("empty", "delete")]
    bad = [ticket(repo, "report " + t) for t in
           ("symlink", "undeclared", "malformed", "../escape", ".tickets/entry", "branch")]
    run(repo, BIN, "swarm", "2", "--once", status=1)
    assert all(show(repo, tid)["status"] == "done" for tid in good)
    assert all(show(repo, tid)["status"] == "open" for tid in bad)
    assert (repo / 'quoted "path" 🐝').read_text() == "ok" and not (repo / "delete me").exists()
    assert (repo / "local").read_text() == "local edits"


def test_store_and_wait_states(base):
    repo = repo_at(base, "shared store")
    other = base / "linked checkout"
    run(repo, "git", "worktree", "add", "-qb", "linked", str(other))
    nested = other / "nested"
    nested.mkdir()
    run(nested, BIN, "swarm", "1", "--once")
    store = os.path.relpath(repo / ".tickets", nested)
    run(nested, BIN, "--dir", store, "swarm", "1", "--once")
    run(nested, BIN, "swarm", "1", "--once", "--dir", ".", status=1)
    held = ticket(repo, "held")
    token = json.loads(run(repo, BIN, "claim", held, "--json"))["claim_token"]
    dependent = ticket(repo, "dependent", held)
    def watch(limit, sig):
        p = subprocess.Popen([BIN, "swarm", limit, "--plain"], cwd=nested,
                             stderr=subprocess.PIPE, text=True)
        time.sleep(2.4)
        p.send_signal(sig)
        _, err = p.communicate(timeout=10)
        assert p.returncode == 128 + sig, err
        return err
    assert "All slots are in use. Waiting..." in watch("1", signal.SIGHUP)
    assert "waiting for prerequisites" in watch("2", signal.SIGTERM)
    assert show(repo, dependent)["status"] == "open"
    run(repo, BIN, "done", held, "--token", token)
    run(nested, BIN, "swarm", "1", "--once")
    assert (other / "dependent").is_file() and not (repo / "dependent").exists()
    run(other, "git", "switch", "--detach")
    run(other, BIN, "swarm", "1", "--once", status=1)


def test_terminal_helpers(base):
    repo = repo_at(base, "terminal with 'quotes'")
    tid = ticket(repo, "terminal job")
    herdr = base / "herdr"
    herdr.write_text("""#!/bin/sh
set -eu
case "$1 $2" in
'workspace create')
    if test -f "$MOCK_HERDR_BAD"; then echo '{}'; else
        echo '{"result":{"tab":{"tab_id":"tab"},"root_pane":{"pane_id":"supervisor"}}}'
    fi ;;
 'pane report-agent'|'pane report-metadata'|'pane release-agent') echo "$*" >> "$SIDEBAR_CALLS" ;;
'tab rename') test "$3" = tab ;;
'pane run') test "$3" = supervisor && /bin/sh -c "$4" ;;
'tab create') exit 1 ;; # Even a failed log tab must leave the assignment running.
*) exit 7 ;;
esac
""")
    herdr.chmod(0o755)
    bad = base / "malformed"
    note = "keep 'quotes', $HOME and\nthis second line verbatim"
    env = dict(os.environ, HERDR_ENV="1", HERDR_WORKSPACE_ID="workspace", MOCK_HERDR_BAD=str(bad))
    env["expected hint"] = note
    args = [BIN, "swarm", "1", "--herdr", "--once", "--note", note]
    # The log pane registers itself and releases its entry on completion.
    env["HERDR_PANE_ID"] = "demo:worker"
    calls = base / "sidebar-calls"
    env["SIDEBAR_CALLS"] = str(calls)
    finished_log = base / "finished.log"
    finished_log.write_text("worker activity")
    finished_log.with_suffix(".finished").touch()
    sidebar = [BIN, "swarm", "--herdr-worker", str(finished_log), str(os.getpid()),
               "claude", "Haiku 5.5", "Count the trails"]
    p = subprocess.run(sidebar, env=env, capture_output=True, text=True, timeout=5)
    assert p.returncode == 0 and p.stdout == "worker activity"
    actions = calls.read_text().splitlines()
    assert len(actions) == 3 and "report-agent demo:worker" in actions[0]
    assert "--state working" in actions[0] and "--title Count the trails" in actions[1]
    assert "--display-agent Haiku 5.5" in actions[1] and "release-agent demo:worker" in actions[2]
    bad.touch()
    p = subprocess.run(args, cwd=repo, env=env, capture_output=True, timeout=10)
    assert p.returncode == 1 and show(repo, tid)["status"] == "open"
    bad.unlink()
    p = subprocess.run(args, cwd=repo, env=env, capture_output=True, timeout=30)
    assert p.returncode == 0 and b"could not open log window" in p.stderr, p.stderr
    assert show(repo, tid)["status"] == "done"

    log = base / "ticket.log"
    log.write_bytes(b"first\n")
    follower = subprocess.Popen([BIN, "swarm", "--follow-log", str(log), str(os.getpid())],
                                stdout=subprocess.PIPE)
    assert follower.stdout.readline() == b"first\n"
    with log.open("ab") as f:
        f.write(b"final bytes")
    log.with_suffix(".finished").touch()
    assert follower.communicate(timeout=5)[0] == b"final bytes" and follower.returncode == 0
    log.with_suffix(".finished").unlink()
    assert run(repo, BIN, "swarm", "--follow-log", str(log), str(follower.pid)) == "first\nfinal bytes"


def test_live_dashboard(base):
    repo = repo_at(base, "dashboard")
    held = ticket(repo, "External assignment")
    run(repo, BIN, "claim", held, "--by", "external-worker")
    local = ticket(repo, "hang dashboard")
    queued = ticket(repo, "Queue " + "界" * 24, local)
    gate = base / "finish-worker"
    master, slave = os.openpty()
    def resize(rows, cols):
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
    resize(20, 100)
    env = dict(os.environ, TERM="xterm-256color")
    env.pop("TMUX_PANE", None)
    p = subprocess.Popen([BIN, "swarm", "2", "--supervise", "tmux", "--claude", "claude-haiku-5-5"],
                         cwd=repo, env=env, stdin=subprocess.DEVNULL, stderr=slave)
    def frame(*markers):
        data = b""
        until = time.monotonic() + 8
        while time.monotonic() < until:
            if select.select([master], [], [], .2)[0]:
                data += os.read(master, 65536)
                raw = data.rsplit(b"\x1b[H", 1)[-1]
                if b"\x1b[J" in raw:
                    view = re.sub(rb"\x1b\[[0-9;]*[mKJ]", b"", raw).decode()
                    if all(marker in view for marker in markers):
                        return view
        raise AssertionError(data[-2000:])
    try:
        view = frame("Running  2/2", "external-worker", "Haiku 5.5", "Blocked")
        rows = view.split("could not open log window")[0]
        assert local not in rows and queued not in rows and "0 failed" not in view
        assert re.search(r"hang dashboard +\d+s +Haiku 5\.5", view), view
        assert "/tmp/" not in view and "assigned to" not in view
        logfile = next(base.glob("agenticket-swarm-*/" + local + ".log"))
        deadline = time.monotonic() + 5
        while "Read  trails.csv" not in logfile.read_text() and time.monotonic() < deadline:
            time.sleep(.05)
        activity = logfile.read_text()
        assert "Checking the input." in activity and "Read  trails.csv" in activity
        assert "internal-fixture" not in activity
        resize(9, 32)
        view = frame("Running  2/2", "Blocked", "Ctrl-C")
        assert local not in view and queued not in view
        assert re.search(r"hang dashboard +[1-9]\d*s", view), view
        for line in view.splitlines():
            assert sum(2 if unicodedata.east_asian_width(c) in ("W", "F") else 1 for c in line) <= 32
        resize(20, 100)
        gate.touch()
        view = frame("2 done", "Running  1/2")
        assert "Queue  " not in view
        assert show(repo, queued)["status"] == "done"
    finally:
        gate.touch()
        p.send_signal(signal.SIGINT)
        p.wait(timeout=10)
        os.close(slave)
        os.close(master)
        gate.unlink()


def test_shared_capacity(base):
    repo = repo_at(base, "shared capacity")
    ids = [ticket(repo, f"contender {i}") for i in range(8)]
    claims = [subprocess.Popen([BIN, "claim", tid, "--max-in-progress", "2", "--json"], cwd=repo,
                               stdout=subprocess.PIPE, text=True) for tid in ids]
    for claim in claims:
        claim.communicate(timeout=10)
    assert sorted(p.returncode for p in claims) == [0, 0, 2, 2, 2, 2, 2, 2]
    assert json.loads(run(repo, BIN, "stats", "--json"))["in_progress"] == 2


def test_competing_supervisors(base):
    repo = repo_at(base, "two supervisors")
    ids = [ticket(repo, "hang " + str(i)) for i in range(3)]
    gate = base / "finish-worker"
    workers = [subprocess.Popen([BIN, "swarm", "2", "--plain"], cwd=repo,
                                stderr=subprocess.PIPE, text=True) for _ in range(2)]
    try:
        until = time.monotonic() + 10
        while len(events()) < 2 and time.monotonic() < until:
            time.sleep(.1)
        assert len(events()) == 2 and len({e[1] for e in events()}) == 2
        for p in workers:
            p.send_signal(signal.SIGINT)
        for p in workers:
            _, err = p.communicate(timeout=10)
            assert p.returncode == 130, err
        gate.touch()
        until = time.monotonic() + 10
        while sum(show(repo, tid)["status"] == "done" for tid in ids) < 2 and time.monotonic() < until:
            time.sleep(.1)
        assert sorted(show(repo, tid)["status"] for tid in ids) == ["done", "done", "open"]
    finally:
        for p in workers:
            if p.poll() is None:
                p.kill()
                p.wait()
        if gate.exists():
            gate.unlink()


def test_watch_interrupt(base):
    repo = repo_at(base, "watch")
    p = subprocess.Popen([BIN, "swarm", "1"], cwd=repo, stderr=subprocess.PIPE, text=True)
    try:
        time.sleep(2.4)
        assert p.poll() is None
        tid = ticket(repo, "hang")
        deadline = time.monotonic() + 10
        while not events() and time.monotonic() < deadline:
            time.sleep(0.1)
        pid = events()[0][-1]
        queued = ticket(repo, "leave this queued")
        p.send_signal(signal.SIGINT)
        _, err = p.communicate(timeout=10)
        assert p.returncode == 130 and "dispatch stopped" in err, err
        assert err.count("No open tickets. Waiting...") == 1, err
        assert show(repo, tid)["status"] == "in_progress"
        os.kill(pid, 0)
        # Restarting dispatch respects the previous supervisor's live lease.
        run(repo, BIN, "swarm", "1", "--once")
        assert show(repo, queued)["status"] == "open"
        (base / "finish-worker").touch()
        deadline = time.monotonic() + 10
        while show(repo, tid)["status"] != "done" and time.monotonic() < deadline:
            time.sleep(0.1)
        assert show(repo, tid)["status"] == "done" and (repo / "hang").is_file()
        assert show(repo, queued)["status"] == "open"
    finally:
        if p.poll() is None:
            p.kill()
            p.wait()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="agenticket swarm test ") as temp:
        base = Path(temp)
        for key in ("AGENTICKET_DIR", "AGENTICKET_AGENT"):
            os.environ.pop(key, None)
        for role in ("AUTHOR", "COMMITTER"):
            os.environ.setdefault(f"GIT_{role}_NAME", "Joe Schmoe")
            os.environ.setdefault(f"GIT_{role}_EMAIL", "joe.schmoe@example.invalid")
        for harness in ("codex", "omp", "pi", "claude", "launcher"):
            path = base / harness
            path.write_text(FAKE)
            path.chmod(0o755)
        os.environ["PATH"] = str(base) + os.pathsep + os.environ["PATH"]
        for test in (test_rotation, test_model_selection, test_failures, test_merge_conflict,
                     test_completion_reports, test_store_and_wait_states, test_terminal_helpers,
                     test_live_dashboard, test_shared_capacity, test_competing_supervisors, test_watch_interrupt):
            os.environ["EVENTS"] = str(base / (test.__name__ + ".log"))
            test(base)
    print("Swarm integration tests passed")
