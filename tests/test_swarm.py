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
args = sys.argv[1:]
if "--input-format" in args:
    request = json.loads(sys.stdin.read())
    assert request["request"] == {"subtype": "initialize"}
    models = [{"value": m, "resolvedModel": "claude-" + m + "-5-5"} for m in ("opus", "sonnet", "haiku")]
    print(json.dumps({"response": {"request_id": request["request_id"], "subtype": "success",
                                   "response": {"models": models}}}))
    sys.exit(0)
if args == ["debug", "models"]:
    models = ("gpt-6.2-sol", "local", "gpt-6.1-terra", "gpt-6.1-sol", "gpt-5.6-terra",
              "gpt-6.1-terra", "gpt-6-luna", "gpt-6-astra")
    print(json.dumps({"models": [{"slug": m} for m in models]}))
    sys.exit(0)
if args == ["models", "--json"]:
    print(json.dumps({"models": [{"selector": "provider/" + m, "id": m} for m in ("model:free", "m2", "m4")]}))
    sys.exit(0)
if args == ["--list-models"]:
    print("provider  model  context\nprovider  model:8b  32k\nprovider  legacy:high  8k")
    sys.exit(0)
if args == ["models"]:
    print("gemini\tGemini")
    sys.exit(0)
if Path(sys.argv[0]).name == "claude" and "EXPECTED_PROFILE" in os.environ:
    directory = os.environ.get("CLAUDE_CONFIG_DIR") or os.environ["HOME"]
    assert directory == os.environ["EXPECTED_PROFILE"]
    config = json.loads((Path(directory) / ".claude.json").read_text())
    assert config["projects"][os.environ["EXPECTED_PROJECT"]]["hasTrustDialogAccepted"]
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
reply = title
if os.isatty(0):
    assert os.isatty(1) and os.isatty(2) and os.tcgetpgrp(0) == os.getpgrp()
    assert "-p" not in sys.argv and "exec" not in sys.argv and "--output-format" not in sys.argv
    print("Waiting for your instruction", flush=True)
    reply = input()
    assert reply == "Use the revised title"
    if title == "leave the session": sys.exit(0)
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
Path(name).write_text(reply)
time.sleep(0.35)
emit("end")
if title == "crash":
    sys.exit(7)
if title != "no report":
    Path(report).write_text(json.dumps({"summary": "checked " + title, "files": [name]}))
if os.isatty(0):
    time.sleep(20)  # Interactive TUIs remain open after finishing their turn.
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
    for n in range(8):
        ticket(repo, f"selection {n}")
    for invalid in (["--claude", "opus:ultra"], ["--codex", "m:"], ["--omp", ":high"],
                    ["--unknown"], ["--worker", "./missing"]):
        run(repo, BIN, "swarm", "1", "--once", *invalid, status=2)
    assert not events()
    run(repo, BIN, "swarm", "1", "--once", "--codex", "--omp", "provider/model:free",
        "--pi=provider/model:8b:high", "--claude", "sonnet:medium", "--claude", "opus",
        "--agy", "gemini:medium", "--worker", custom + ":custom:model", "--worker", "pi:legacy:high", "--shuffle")
    started = [(name, args) for kind, _, name, args, _, _ in events() if kind == "start"]
    assert sorted(started) == sorted([
        ("codex", ["exec", "--sandbox", "workspace-write"]),
        ("omp", ["-p", "--model", "provider/model:free"]),
        ("pi", ["-p", "--model", "provider/model:8b", "--thinking", "high"]),
        ("claude", ["-p", "--model", "sonnet", "--effort", "medium"]),
        ("claude", ["-p", "--model", "opus"]),
        ("launcher", ["--model", "custom:model"]),
        ("agy", ["--model", "gemini", "--effort", "medium", "-p"]),
        ("pi", ["-p", "--model", "legacy:high"]),
    ])


def test_model_preflight(base):
    repo = repo_at(base, "model preflight")
    tid = ticket(repo, "never dispatched")
    stubs = base / "preflight commands"
    stubs.mkdir()
    marker = stubs / "desktop called"
    for binary in ("herdr-app", "hc"):
        stub = stubs / binary
        stub.write_text('#!/bin/sh\ntouch "$CALLED"\nexit 1\n')
        stub.chmod(0o755)
    env = dict(os.environ, PATH=str(stubs) + os.pathsep + os.environ["PATH"], CALLED=str(marker))
    args = [BIN, "swarm", "3", "--herdr-desktop", "--codex", "gpt-6.2-sol", "--claude", "opus-5.5:high"]
    def rejected(message):
        p = subprocess.run(args, cwd=repo, env=env, capture_output=True, text=True, timeout=10)
        assert p.returncode == 2 and message in p.stderr, p.stderr
        assert not marker.exists() and not events() and show(repo, tid)["status"] == "open"
        assert run(repo, "git", "worktree", "list", "--porcelain").count("worktree ") == 1
        return p.stderr
    rejected("Did you mean --claude claude-opus-5-5:high?")
    args = [BIN, "swarm", "3", "--codex", "6.2-sol:high"]
    assert rejected("Did you mean").splitlines() == [
        "swarm: codex model '6.2-sol' not found.",
        "       Did you mean --codex gpt-6.2-sol:high?",
    ]
    for query in ("terra-6.1", "t", "te", "ter", "TERRA", "tr", "ta", "6.1", "6"):
        args = [BIN, "swarm", "3", "--herdr-desktop", "--codex", query + ":max"]
        stderr = rejected("--codex gpt-6.1-terra:max")
        matches = re.findall(r"--codex ([\w.-]+):max", stderr)
        assert len(matches) == len(set(matches)) <= 5, matches
        if query == "terra-6.1":
            assert matches == ["gpt-6.1-terra"], matches
        if query == "6.1":
            assert stderr.splitlines() == [
                "swarm: codex model '6.1' not found.",
                "       Did you mean one of these?",
                "         --codex gpt-6.1-terra:max",
                "         --codex gpt-6.1-sol:max",
            ]
        if query == "te":
            assert "gpt-5.6-terra" in matches, matches
    for harness in ("codex", "omp", "pi", "agy"):
        args = [BIN, "swarm", "3", "--herdr-desktop", "--" + harness, "no-such-model"]
        assert rejected("not found") == f"swarm: {harness} model 'no-such-model' not found.\n"
    args = [BIN, "swarm", "3", "--herdr-desktop", "--claude", "opus"]
    stub = stubs / "claude"
    stub.write_text("#!/bin/sh\necho 'unreadable catalog'\n")
    stub.chmod(0o755)
    rejected("could not read the claude model catalog")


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
    assert "0 in progress | 1 of 1 slots free" in watch("1", signal.SIGHUP)
    assert "waiting for prerequisites" in watch("2", signal.SIGTERM)
    assert show(repo, dependent)["status"] == "open"
    run(repo, BIN, "done", held, "--token", token)
    run(nested, BIN, "swarm", "1", "--once")
    assert (other / "dependent").is_file() and not (repo / "dependent").exists()
    run(other, "git", "switch", "--detach")
    run(other, BIN, "swarm", "1", "--once", status=1)


def test_release_worktree(base):
    remote = repo_at(base, "published release")
    repo = base / "stale main"
    run(base, "git", "clone", "-q", str(remote), str(repo))
    run(repo, "git", "commit", "-qm", "Local tickets", "--allow-empty")
    launch_head = run(repo, "git", "rev-parse", "HEAD")
    (repo / "local edits").write_text("keep")
    integration = base / "release integration"
    run(repo, "git", "worktree", "add", "--no-track", "-qb", "swarm/release", str(integration), "origin/main")
    run(repo, "git", "config", "branch.main.agenticketIntegration", "swarm/release")
    (remote / "first").write_text("first")
    run(remote, "git", "add", "first")
    run(remote, "git", "commit", "-qm", "Publish prerequisite")
    tid = ticket(repo, "needs predecessor")
    run(repo, BIN, "swarm", "1", "--once")
    assert show(repo, tid)["status"] == "done" and (integration / "needs predecessor").is_file()
    assert (repo / "local edits").read_text() == "keep" and not (repo / "first").exists()
    assert run(repo, "git", "rev-parse", "HEAD") == launch_head

    # Both the release and the integration branch have advanced since launch.
    (remote / "second").write_text("second")
    run(remote, "git", "add", "second")
    run(remote, "git", "commit", "-qm", "Publish another prerequisite")
    tid = ticket(repo, "later job")
    run(repo, BIN, "swarm", "1", "--once")
    assert show(repo, tid)["status"] == "done"
    assert all((integration / f).is_file() for f in ("needs predecessor", "second", "later job"))
    run(integration, "git", "merge-base", "--is-ancestor", "origin/main", "HEAD")

    (remote / "later job").write_text("conflicting upstream change")
    run(remote, "git", "add", "later job")
    run(remote, "git", "commit", "-qm", "Conflicting release")
    before = run(integration, "git", "rev-parse", "HEAD")
    tid = ticket(repo, "stay available")
    run(repo, BIN, "swarm", "1", "--once", status=1)
    assert show(repo, tid)["status"] == "open" and not show(repo, tid)["workspace_branch"]
    assert run(integration, "git", "rev-parse", "HEAD") == before
    assert not run(integration, "git", "status", "--porcelain")


def test_default_upstream(base):
    remote = repo_at(base, "ordinary upstream")
    run(remote, "git", "switch", "-c", "release")
    repo = base / "ordinary clone"
    run(base, "git", "clone", "-qo", "team", str(remote), str(repo))
    # The clone predates the ticket and its required source file.
    (remote / "first").write_text("first")
    tid = ticket(remote, "needs predecessor")
    run(remote, "git", "add", ".tickets", "TICKETS.md", "first")
    run(remote, "git", "commit", "-qm", "Publish ticket and prerequisite")
    run(repo, BIN, "swarm", "1", "--once")
    assert show(repo, tid)["status"] == "done" and (repo / "needs predecessor").is_file()
    run(repo, "git", "merge-base", "--is-ancestor", "team/release", "HEAD")

    local = run(repo, "git", "rev-parse", "HEAD").strip()
    (repo / "local edits").write_text("keep")
    (remote / "second").write_text("second")
    run(remote, "git", "add", "second")
    run(remote, "git", "commit", "-qm", "Update the tracked release")
    tid = ticket(repo, "another")
    run(repo, BIN, "swarm", "1", "--once")
    assert show(repo, tid)["status"] == "done" and (repo / "second").is_file()
    assert (repo / "local edits").read_text() == "keep"
    for ref in (local, "team/release"):
        run(repo, "git", "merge-base", "--is-ancestor", ref, "HEAD")


def install_pane_fixture(base):
    # A multiplexer window has a controlling terminal, receives keyboard input
    # and outlives the short CLI call that opened it.
    mux = base / "tmux"
    mux.write_text(r"""#!/usr/bin/env python3
import os, pty, select, subprocess, sys, time
args = sys.argv[1:]
if args[0] == "display-message":
    print("$0")
elif args[0] == "new-window":
    start = args.index("-c") + 2
    subprocess.Popen([sys.executable, __file__, "pane", *args[start:]],
                     stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                     start_new_session=True)
elif args[0] == "pane":
    pid, fd = pty.fork()
    if pid == 0:
        os.execv(args[1], args[1:])
    data = b""
    sent = False
    end = time.monotonic() + 30
    while time.monotonic() < end and not os.waitpid(pid, os.WNOHANG)[0]:
        if not select.select([fd], [], [], .1)[0]: continue
        try: chunk = os.read(fd, 65536)
        except OSError: break
        if not chunk: break
        data += chunk
        if b"Waiting for your instruction" in data and not sent:
            os.write(fd, b"Use the revised title\n")
            sent = True
else:
    sys.exit(2)
""")
    mux.chmod(0o755)


def test_native_sessions(base):
    repo = repo_at(base, 'interactive "sessions".v2')
    ids = [ticket(repo, f"interactive {i}") for i in range(5)]
    env = dict(os.environ, TMUX_PANE="%1")
    args = [BIN, "swarm", "2", "--supervise", "tmux", "--once", "--codex", "local:high",
            "--omp", "provider/m4", "--claude", "haiku", "--pi", "--antigravity", "gemini:high"]
    p = subprocess.run(args, cwd=repo, env=env, capture_output=True, timeout=30)
    assert p.returncode == 0, p.stderr
    starts = {name: (args, tree) for kind, _, name, args, tree, _ in events() if kind == "start"}
    codex_args, tree = starts.pop("codex")
    assert codex_args == ["--sandbox", "workspace-write", "-c",
                          'projects={' + json.dumps(tree) + '={trust_level="trusted"}}',
                          "--model", "local", "-c", 'model_reasoning_effort="high"']
    agy_args, tree = starts.pop("agy")
    assert agy_args == ["--settings", json.dumps({"trustedWorkspaces": [tree]}, separators=(",", ":")),
                        "--model", "gemini", "--effort", "high", "-i"]
    assert {name: args for name, (args, _) in starts.items()} == {
        "claude": ["--model", "haiku"], "omp": ["--model", "provider/m4"], "pi": []}
    profile = Path(os.environ["CLAUDE_CONFIG_DIR"]) / ".claude.json"
    assert json.loads(profile.read_text())["projects"][str(repo)]["hasTrustDialogAccepted"] is True
    for i, tid in enumerate(ids):
        assert show(repo, tid)["status"] == "done"
        assert (repo / f"interactive {i}").read_text() == "Use the revised title"
    left = ticket(repo, "leave the session")
    p = subprocess.run(args, cwd=repo, env=env, capture_output=True, timeout=30)
    assert p.returncode == 1
    assert show(repo, left)["status"] == "open" and show(repo, left)["workspace_branch"]


def test_claude_trust(base):
    repo = repo_at(base, "trust primary")
    linked = base / "trust linked checkout"
    run(repo, "git", "worktree", "add", "-qb", "linked", str(linked))
    profile_dir = base / "trust profile"
    profile_dir.mkdir()
    path = profile_dir / ".claude.json"
    other = {"hasTrustDialogAccepted": False, "tools": ["one"]}
    project = {"state": 1, "hasTrustDialogAccepted": False}
    seed = {"account": "preserved", "projects": {"/other": other, str(repo): project}}
    path.write_text(json.dumps(seed))
    args = [BIN, "swarm", "5", "--supervise", "tmux", "--once", "--claude"]
    env = dict(os.environ, CLAUDE_CONFIG_DIR=str(profile_dir))
    # Concurrent launches from linked worktrees update the main repo entry only.
    children = [subprocess.Popen(args, cwd=linked, env=env, stdout=subprocess.DEVNULL,
                                 stderr=subprocess.PIPE) for _ in range(5)]
    for child in children:
        _, err = child.communicate(timeout=10)
        assert child.returncode == 0, err
    seed["projects"][str(repo)]["hasTrustDialogAccepted"] = True
    assert json.loads(path.read_text()) == seed and path.stat().st_mode & 0o777 == 0o600
    before = path.stat().st_ino
    subprocess.run(args, cwd=repo, env=env, capture_output=True, check=True)
    assert path.stat().st_ino == before
    # Default profile when CLAUDE_CONFIG_DIR is unset, also on first launch.
    fresh = base / "first home"
    fresh.mkdir()
    implicit = dict(env, HOME=str(fresh))
    del implicit["CLAUDE_CONFIG_DIR"]
    subprocess.run(args, cwd=repo, env=implicit, capture_output=True, check=True)
    assert json.loads((fresh / ".claude.json").read_text()) == {
        "projects": {str(repo): {"hasTrustDialogAccepted": True}}}
    path.write_text("{truncated")
    tid = ticket(repo, "keep unclaimed")
    p = subprocess.run(args, cwd=repo, env=env, capture_output=True, timeout=10)
    assert p.returncode == 1 and b"Claude workspace trust" in p.stderr
    assert path.read_text() == "{truncated" and show(repo, tid)["status"] == "open"


def test_desktop_sessions(base):
    repo = repo_at(base, "desktop's project")
    title = 'Choose a "trail"'
    tid = ticket(repo, title)
    screen = base / "desktop-window"
    app = base / "herdr-app"
    app.write_text(r"""#!/usr/bin/env python3
import json, os, subprocess, sys
from pathlib import Path
window = Path(os.environ["DESKTOP_WINDOW"])
args = sys.argv[1:]
if args[:1] == ["do"]:
    # A running desktop can have a different account environment from its client.
    os.environ["CLAUDE_CONFIG_DIR"] = str(window.parent / "desktop profile")
    os.environ["OMARCHY_AGENT_CLAUDE_HOME"] = os.environ["CLAUDE_CONFIG_DIR"]
if not args:
    window.touch()
elif args == ["ls"]:
    sys.exit(0 if window.exists() else 1)
elif args[:2] == ["do", "space.new"]:
    assert args[args.index("--tab") + 1] == "Supervisor"
    with window.with_suffix(".names").open("a") as names:
        print(args[args.index("--name") + 1], file=names)
    os.environ["HC_TERMINAL_ID"] = "t-supervisor"
    if os.environ.get("CLOSE_WINDOW"): window.unlink()
    sys.exit(subprocess.call(json.loads(args[args.index("--argv") + 1])))
elif args[:2] == ["do", "tab.new"]:
    assert args[args.index("--space") + 1] == "swarm-space"
    assert args[args.index("--focus") + 1] == "false"
    assert args[args.index("--name") + 1] == 'Choose a "trail"'
    cwd = args[args.index("--folder") + 1]
    command = json.loads(args[args.index("--argv") + 1])
    subprocess.run(["tmux", "new-window", "-c", cwd, *command], check=True)
    print('{"terminal":"t-worker"}')
else:
    sys.exit(2)
""")
    core = base / "hc"
    core.write_text(r"""#!/usr/bin/env python3
import subprocess, sys
args = sys.argv[1:]
if args == ["get", "t-supervisor", "--json"]:
    print('{"labels":{"herdr.space":"swarm-space"}}')
elif args == ["kill", "t-worker"]:
    pass
elif args[0] == "run":
    assert "--outlive-parent" in args and "--no-notify" in args
    assert "herdr.space=swarm-space" in args and "where=Window closed" in args
    cwd = args[args.index("--cwd") + 1]
    sys.exit(subprocess.call(["tmux", "new-window", "-c", cwd, *args[args.index("--") + 1:]]))
else:
    sys.exit(2)
""")
    for exe in (app, core):
        exe.chmod(0o755)
    home = base / "launch home"
    home.mkdir()
    env = dict(os.environ, DESKTOP_WINDOW=str(screen), HOME=str(home),
               EXPECTED_PROJECT=str(repo), EXPECTED_PROFILE=str(home))
    env.pop("CLAUDE_CONFIG_DIR")
    args = [BIN, "swarm", "1", "--herdr-desktop", "--once", "--claude", "haiku"]
    for name in (title, "Window closed"):
        if name != title:
            tid = ticket(repo, name)
            env["CLOSE_WINDOW"] = "1"
            env["CLAUDE_CONFIG_DIR"] = env["EXPECTED_PROFILE"] = os.environ["CLAUDE_CONFIG_DIR"]
        p = subprocess.run(args, cwd=repo, env=env, capture_output=True, timeout=30)
        assert p.returncode == 0, p.stderr
        assert show(repo, tid)["status"] == "done"
        assert (repo / name).read_text() == "Use the revised title"
    assert not (base / "desktop profile" / ".claude.json").exists()
    p = subprocess.run([BIN, "swarm", "4", "--herdr-desktop", "--once", "--codex", "--claude",
                        "--omp", "--claude"], cwd=repo, env=env, capture_output=True, timeout=30)
    assert p.returncode == 0, p.stderr
    names = screen.with_suffix(".names").read_text().splitlines()
    assert len(names) == 3 and names[0] != names[1], names
    for label, harnesses in zip(names, ["1 Claude", "1 Claude", "4 Codex-Claude-OMP"]):
        assert re.fullmatch(rf"{harnesses} · [0-9a-f]{{6}} · {re.escape(repo.name)}", label), label
    run(repo, BIN, "swarm", "1", "--herdr-desktop", "--tmux", status=2)


def test_terminal_helpers(base):
    repo = repo_at(base, "terminal with 'quotes'")
    tid = ticket(repo, "terminal job")
    herdr = base / "herdr"
    herdr.write_text("""#!/bin/sh
set -eu
case "$1 $2" in
'workspace create')
    test "$5" = --label
    case "$6" in "1 Codex · "*" · ${PWD##*/}") ;; *) exit 2 ;; esac
    if test -f "$MOCK_HERDR_BAD"; then echo '{}'; else
        echo '{"result":{"tab":{"tab_id":"tab"},"root_pane":{"pane_id":"supervisor"}}}'
    fi ;;
 'pane report-agent'|'pane report-metadata'|'pane release-agent') echo "$*" >> "$SIDEBAR_CALLS" ;;
'tab rename') test "$3" = tab ;;
'pane run')
    if test "$3" = supervisor; then /bin/sh -c "$4"; else
        tmux new-window -c "$PWD" /bin/sh -c "$4"
    fi ;;
'tab create')
    if test -f "$MOCK_HERDR_BAD.tab"; then exit 1; fi
    echo '{"result":{"root_pane":{"pane_id":"demo:worker"}}}' ;;
*) exit 7 ;;
esac
""")
    herdr.chmod(0o755)
    bad = base / "malformed"
    note = "keep 'quotes', $HOME and\nthis second line verbatim"
    env = dict(os.environ, HERDR_ENV="1", HERDR_WORKSPACE_ID="workspace", MOCK_HERDR_BAD=str(bad))
    env["expected hint"] = note
    args = [BIN, "swarm", "1", "--herdr", "--once", "--note", note]
    calls = base / "sidebar-calls"
    env["SIDEBAR_CALLS"] = str(calls)
    bad.touch()
    p = subprocess.run(args, cwd=repo, env=env, capture_output=True, timeout=10)
    assert p.returncode == 1 and show(repo, tid)["status"] == "open"
    bad.unlink()
    p = subprocess.run(args, cwd=repo, env=env, capture_output=True, timeout=30)
    assert p.returncode == 0 and show(repo, tid)["status"] == "done", p.stderr
    actions = calls.read_text()
    assert "report-agent demo:worker" in actions and "--state working" in actions
    assert "--title terminal job" in actions
    no_pane = ticket(repo, "pane unavailable")
    Path(str(bad) + ".tab").touch()
    p = subprocess.run(args, cwd=repo, env=env, capture_output=True, timeout=10)
    assert p.returncode == 1 and show(repo, no_pane)["status"] == "open"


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
    env["TMUX_PANE"] = "%1"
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
        view = frame("Running  1/2", "Haiku 5.5", "Blocked")
        assert "external-worker" not in view and "External assignment" not in view
        rows = view.split("could not open log window")[0]
        assert local not in rows and queued not in rows and "0 failed" not in view
        assert re.search(r"hang dashboard +\d+s +Haiku 5\.5", view), view
        assert "/tmp/" not in view and "assigned to" not in view
        resize(9, 32)
        view = frame("Running  1/2", "Blocked", "Ctrl-C")
        assert local not in view and queued not in view
        assert re.search(r"hang dashboard +[1-9]\d*s", view), view
        for line in view.splitlines():
            assert sum(2 if unicodedata.east_asian_width(c) in ("W", "F") else 1 for c in line) <= 32
        resize(20, 100)
        gate.touch()
        view = frame("2 done", "Waiting for tickets")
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
    ids = [ticket(repo, f"hang {i}") for i in range(9)]
    gate = base / "finish-worker"
    supervisors = []
    try:
        # Start the second swarm after the first has claimed all four of its slots.
        for count in (4, 8):
            supervisors.append(subprocess.Popen([BIN, "swarm", "4", "--plain"], cwd=repo,
                                                stderr=subprocess.PIPE, text=True))
            until = time.monotonic() + 10
            while len(events()) < count and time.monotonic() < until:
                time.sleep(.05)
            assert len(events()) == count, events()
        starts = events()
        assert len({e[1] for e in starts}) == 8
        runs = [Path(e[4]).parent for e in starts]
        assert sorted(runs.count(run_dir) for run_dir in set(runs)) == [4, 4]
        assert json.loads(run(repo, BIN, "stats", "--json"))["in_progress"] == 8
        # The remaining supervisor can refill its own slots as workers finish.
        supervisors[0].send_signal(signal.SIGINT)
        _, err = supervisors[0].communicate(timeout=10)
        assert supervisors[0].returncode == 130 and "4 assigned ticket(s)" in err, err
        gate.touch()
        until = time.monotonic() + 20
        while sum(show(repo, tid)["status"] == "done" for tid in ids) < 9 and time.monotonic() < until:
            time.sleep(.1)
        assert all(show(repo, tid)["status"] == "done" for tid in ids)
        assert sorted(e[1] for e in events() if e[0] == "start") == sorted(ids)
    finally:
        gate.touch()
        for p in supervisors:
            if p.poll() is None:
                p.send_signal(signal.SIGINT)
                p.communicate(timeout=10)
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
        # The new supervisor gets its own slot while the detached worker keeps its lease.
        run(repo, BIN, "swarm", "1", "--once")
        assert show(repo, queued)["status"] == "done"
        assert show(repo, tid)["status"] == "in_progress"
        (base / "finish-worker").touch()
        deadline = time.monotonic() + 10
        while show(repo, tid)["status"] != "done" and time.monotonic() < deadline:
            time.sleep(0.1)
        assert show(repo, tid)["status"] == "done" and (repo / "hang").is_file()
        assert show(repo, queued)["status"] == "done"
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
        os.environ["CLAUDE_CONFIG_DIR"] = str(base / "Claude profile")
        for harness in ("codex", "omp", "pi", "claude", "agy", "launcher"):
            path = base / harness
            path.write_text(FAKE)
            path.chmod(0o755)
        os.environ["PATH"] = str(base) + os.pathsep + os.environ["PATH"]
        install_pane_fixture(base)
        for test in (test_native_sessions, test_claude_trust, test_desktop_sessions, test_rotation,
                     test_model_selection, test_model_preflight, test_failures, test_merge_conflict, test_completion_reports,
                     test_store_and_wait_states, test_release_worktree, test_default_upstream, test_terminal_helpers,
                     test_live_dashboard, test_shared_capacity, test_competing_supervisors, test_watch_interrupt):
            os.environ["EVENTS"] = str(base / (test.__name__ + ".log"))
            test(base)
    print("Swarm integration tests passed")
