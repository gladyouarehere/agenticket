"""End-to-end tests with local harness executables. No model calls."""

import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time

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
if title == "hang":
    deadline = time.monotonic() + 15
    while not (events.parent / "finish-worker").exists():
        assert time.monotonic() < deadline
        time.sleep(0.05)
if title == "needs predecessor":
    assert Path("first").read_text() == "first"
if "expected hint" in os.environ:
    assert os.environ["expected hint"] in prompt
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
        "--pi", "provider/model:8b:high", "--claude", "sonnet:medium", "--claude", "opus",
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


def test_shared_capacity(base):
    repo = repo_at(base, "shared capacity")
    ids = [ticket(repo, f"contender {i}") for i in range(8)]
    claims = [subprocess.Popen([BIN, "claim", tid, "--max-in-progress", "2", "--json"], cwd=repo,
                               stdout=subprocess.PIPE, text=True) for tid in ids]
    for claim in claims:
        claim.communicate(timeout=10)
    assert sorted(p.returncode for p in claims) == [0, 0, 2, 2, 2, 2, 2, 2]
    assert json.loads(run(repo, BIN, "stats", "--json"))["in_progress"] == 2


def test_watch_interrupt(base):
    repo = repo_at(base, "watch")
    p = subprocess.Popen([BIN, "swarm", "1"], cwd=repo, stderr=subprocess.PIPE, text=True)
    try:
        time.sleep(0.4)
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
                     test_shared_capacity, test_watch_interrupt):
            os.environ["EVENTS"] = str(base / (test.__name__ + ".log"))
            test(base)
    print("Swarm integration tests passed")
