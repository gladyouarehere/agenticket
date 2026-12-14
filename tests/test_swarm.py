"""End-to-end tests with local harness executables. No model calls."""

import fcntl
import json
import os
from pathlib import Path
import re
import select
import signal
import socket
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


class TerminalSupervisor(subprocess.Popen):
    """Deliver real keypresses to the foreground process group of a private PTY."""

    def __init__(self, args, *, dashboard=False, **kwargs):
        self.master, self.slave = os.openpty()
        self.saved = termios.tcgetattr(self.slave)

        def foreground():
            os.setsid()
            fcntl.ioctl(0, termios.TIOCSCTTY, 0)

        super().__init__(args, stdin=self.slave, stderr=self.slave if dashboard else subprocess.PIPE,
                         text=True, preexec_fn=foreground, **kwargs)

    def press(self, key):
        os.write(self.master, key)

    def resize(self, rows, cols):
        fcntl.ioctl(self.slave, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

    def frame(self, *markers):
        data = b""
        until = time.monotonic() + 8
        while time.monotonic() < until:
            if select.select([self.master], [], [], .2)[0]:
                data += os.read(self.master, 65536)
                raw = data.rsplit(b"\x1b[H", 1)[-1]
                if b"\x1b[J" in raw:
                    view = re.sub(rb"\x1b\[[0-9;]*[mKJ]", b"", raw).decode()
                    if all(marker in view for marker in markers):
                        return view
        raise AssertionError(data[-2000:])

    def close_terminal(self):
        try:
            if self.poll() is None:
                self.press(b"\x0b")
                self.communicate(timeout=10)
            assert termios.tcgetattr(self.slave) == self.saved, "supervisor left terminal settings changed"
        finally:
            os.close(self.slave)
            os.close(self.master)


FAKE = r'''#!/usr/bin/env python3
from pathlib import Path
import json, os, re, subprocess, sys, time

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
assignment, _, guidance = prompt.partition("\n")
tid = re.fullmatch(r"Work on ticket (tk-[a-f0-9]+)\.", assignment)[1]
base = os.environ["AGENTICKET_BASE"]
assert re.fullmatch(r"[a-f0-9]{40}|[a-f0-9]{64}", base)
tree = Path(os.environ["AGENTICKET_WORKTREE"])
assert tree.is_absolute() and tree.parent.parent.name == ".worktrees" and tree.name.startswith(tid + "-")
if Path(sys.argv[0]).name != "launcher":
    instruction, _, guidance = guidance.partition("\n")
    assert base in instruction and "AGENTICKET_BASE" in instruction
    assert "AGENTICKET_WORKTREE" in instruction and "fully pushed" in instruction
full = any(flag in args for flag in ("--dangerously-skip-permissions",
           "--dangerously-bypass-approvals-and-sandbox", "--approve", "--auto-approve"))
if full:
    assert guidance.count("unattended") == 1
    assert "Decide routine questions yourself" in guidance and "Default to yes" in guidance
    assert "Keep your claim during automatic rate-limit waits" in guidance
    if "Test worker." in guidance:
        assert "Run only the assigned checks" in guidance and "Implement every requirement" not in guidance
    else:
        assert "Implement every requirement" in guidance
    assert "release --blocked" in guidance
    assert "done --implemented" in guidance
else:
    assert not guidance
if Path(sys.argv[0]).name == "claude" and os.isatty(0):
    directory = Path(os.environ["CLAUDE_CONFIG_DIR"])
    storage = os.environ["CLAUDE_SECURESTORAGE_CONFIG_DIR"]
    if "EXPECTED_STORAGE" in os.environ:
        assert storage == os.environ["EXPECTED_STORAGE"]
    assert not any(e.name.startswith((".credentials.json", ".oauth_refresh.lock", ".storage-write.lock"))
                   for e in directory.iterdir())
    account = directory / ".claude.json"
    assert directory.stat().st_mode & 0o777 == 0o700 and account.stat().st_mode & 0o777 == 0o600
    config = json.loads(account.read_text())
    assert config["projects"][str(Path(os.environ["AGENTICKET_DIR"]).parent)]["hasTrustDialogAccepted"]
    if "EXPECTED_PROFILE" in os.environ:
        profile = Path(os.environ["EXPECTED_PROFILE"])
        assert directory != profile and (directory / "projects").samefile(profile / "projects")
    if full:
        assert config["hasCompletedOnboarding"] and config["lspRecommendationDisabled"]
        settings = json.loads(args[args.index("--settings") + 1])
        assert settings["skipDangerousModePermissionPrompt"] and settings["enableAllProjectMcpServers"]
        assert settings["permissions"]["denyInsteadOfPrompting"]
    else:
        assert "lspRecommendationDisabled" not in config and "--settings" not in args
    if "PANE_PROFILES" in os.environ:
        assert config["account"] == "preserved"
        assert (directory / "skills" / "sample").read_text() == "original"
        credentials = Path(storage) / ".credentials.json"
        assert credentials.read_text() == "initial"
        assert (directory / "settings.json").read_text() == '{"theme":"dark"}'
        (directory / "settings.json").write_text('{"theme":"light"}')
        plugin = Path(args[args.index("--plugin-dir") + 1])
        assert plugin.parent == directory and [f.name for f in plugin.iterdir()] == [".lsp.json"]
        servers = json.loads((plugin / ".lsp.json").read_text())
        assert servers["rust-analyzer"] == {"command": str(Path(os.environ["EVENTS"]).parent / "rust-analyzer"),
                                            "extensionToLanguage": {".rs": "rust"}}
        assert servers["ruby-lsp"]["extensionToLanguage"][".rb"] == "ruby"
        profiles = Path(os.environ["PANE_PROFILES"])
        with profiles.open("a") as log:
            print(directory, file=log)
elif "CHECK_NATIVE_PROFILE" in os.environ:
    # Other harnesses and plain Claude keep the caller's account locations.
    for key, value in json.loads(os.environ["CHECK_NATIVE_PROFILE"]).items():
        assert os.environ.get(key) == value, key
cli = os.environ["AGENTICKET_CLI"]
token = os.environ["AGENTICKET_CLAIM_TOKEN"]
assert token not in prompt
project = Path(os.environ["AGENTICKET_DIR"]).parent
title = json.loads(subprocess.check_output([cli, "show", tid, "--json"]))["title"]
events = Path(os.environ["EVENTS"])
def emit(kind):
    with events.open("a") as f:
        print(json.dumps([kind, tid, Path(sys.argv[0]).name, sys.argv[1:-1],
                          str(Path.cwd()), os.getpid()]), file=f)

def wait_until(ready):
    deadline = time.monotonic() + 15
    while not ready():
        assert time.monotonic() < deadline
        time.sleep(0.05)

emit("start")
if "PANE_PROFILES" in os.environ:
    # A worker refreshes once all panes have read the initial login. The test
    # process then signs in again while the same workers are still running.
    if title == "concurrent 0":
        wait_until(lambda: len(profiles.read_text().splitlines()) == 10)
        tmp = credentials.with_suffix(".new")
        tmp.write_text("refreshed")
        tmp.replace(credentials)
    wait_until(lambda: credentials.read_text() == "refreshed")
    emit("refreshed")
    wait_until(lambda: credentials.read_text() == "signed in again")
if title in ("first", "another", "third"):
    # test_rotation needs two overlapping workers, even on a busy machine.
    wait_until(lambda: events.read_text().count('"start"') >= 2)
if Path("AGENTS.md").exists() and Path("AGENTS.md").read_text().strip() == "Publish the ticket branch before closing.":
    tree = project.parent / ("worker-chosen-" + tid)
    subprocess.run(["git", "worktree", "add", "-qb", "worker/" + tid, str(tree)], check=True)
    os.chdir(tree)
    subprocess.run([cli, "workspace", tid, "--token", token], check=True)
reply = title
if os.isatty(0):
    assert os.isatty(1) and os.isatty(2) and os.tcgetpgrp(0) == os.getpgrp()
    assert "-p" not in sys.argv and "exec" not in sys.argv and "--output-format" not in sys.argv
    print("Waiting for your instruction", flush=True)
    reply = input()
    assert reply == "Use the revised title"
    if title == "leave the session": sys.exit(0)
if title.startswith("stop "):
    # Model a background build that has left the worker's process group.
    if title == "stop stubborn":
        import signal
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
    child = subprocess.Popen(["sleep", "30"], start_new_session=True)
    with events.open("a") as f:
        print(json.dumps(["background", tid, Path(sys.argv[0]).name, [], str(Path.cwd()), child.pid]), file=f)
    if title != "stop drain":
        time.sleep(30)
        sys.exit(7)
    wait_until((events.parent / "finish-worker").exists)
    assert child.poll() is None
    child.terminate()
    child.wait()
if title.startswith("pause"):
    subprocess.run([cli, "release", tid, "--token", token, "--note", "Checkpoint"], check=True)
    emit("released")
if title.startswith(("hang", "pause")):
    wait_until((events.parent / "finish-worker").exists)
if title.startswith("pause"):
    # A harness can auto-continue in the original session after a limit resets.
    new = json.loads(subprocess.check_output([cli, "claim", tid, "--json"]))
    assert new["claim_token"] != token
    token = new["claim_token"]
    emit("resumed")
if title == "needs predecessor":
    assert Path("first").read_text() == "first"
name = "shared" if title.startswith("conflict") else title
Path(name).write_text(reply)
time.sleep(0.35)
emit("end")
if title == "crash":
    sys.exit(7)
if title == "no completion":
    sys.exit(0)
if title == "release":
    subprocess.run([cli, "release", tid, "--token", token, "--note", "Project handoff"], check=True)
    sys.exit(0)
if title == "blocked on prerequisite" and not Path("predecessor").exists():
    dep = subprocess.check_output([cli, "add", "--title", "predecessor", "--depends-on", ""], text=True).strip()
    subprocess.run([cli, "update", tid, "--depends-on", dep], check=True)
    subprocess.run([cli, "release", tid, "--token", token, "--blocked", "--note", "Needs " + dep], check=True)
    sys.exit(0)

def git(*args):
    return subprocess.check_output(["git", *args], text=True).strip()

if Path("AGENTS.md").exists():
    policy = Path("AGENTS.md").read_text().strip()
    if policy == "Publish the ticket branch before closing.":
        git("add", "--", name)
        git("commit", "-qm", "Complete " + tid)
        git("push", "-u", "origin", "HEAD")
if title == "linger blocked":
    subprocess.run([cli, "release", tid, "--token", token, "--blocked", "--note", "Device unavailable"], check=True)
else:
    report = ["--implemented", "1=fixture file and check for " + title] if (project / ".agenticket-require-completion").exists() else []
    subprocess.run([cli, "done", tid, "--token", token, "--note", "Checked " + title, *report], check=True)
if os.isatty(0):
    time.sleep(.5)
    Path("after done " + tid).write_text("Project follow-up completed")
if title.startswith("linger"):
    # Stay open like an interactive session, with a background tool in its own session.
    if title == "linger published":
        record = str(Path(os.environ["AGENTICKET_DIR"]).relative_to(project) / (tid + ".md"))
        subprocess.run(["git", "add", "-f", "--", record], cwd=project, check=True)
        subprocess.run(["git", "commit", "-qm", "Close " + tid], cwd=project, check=True)
        subprocess.run(["git", "push", "-q"], cwd=project, check=True)
    child = subprocess.Popen(["sleep", "300"], start_new_session=True)
    with events.open("a") as f:
        print(json.dumps(["background", tid, Path(sys.argv[0]).name, [], str(Path.cwd()), child.pid]), file=f)
    while True:
        time.sleep(1)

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
    run(repo, BIN, "swarm", "2", "--once", "--no-full-access", "--codex", "gpt-6.2-sol:high", "--omp", "provider/m2:max")
    active = set()
    peak = 0
    starts = []
    for kind, tid, name, args, tree, _ in events():
        if kind == "start":
            assert tid not in active and Path(tree) == repo
            active.add(tid)
            starts.append((name, args))
        else:
            active.remove(tid)
        peak = max(peak, len(active))
    assert peak == 2 and not active and len(starts) == len(ids), events()
    assert sorted(starts) == sorted([
        ("codex", ["exec", "--model", "gpt-6.2-sol",
                   "-c", 'model_reasoning_effort="high"']),
        ("omp", ["-p", "--model", "provider/m2", "--thinking", "max"])] * 2)
    assert all(show(repo, tid)["status"] == "done" for tid in ids)
    assert (repo / "first").is_file()
    assert (repo / "needs predecessor").exists()
    assert run(repo, "git", "worktree", "list", "--porcelain").count("worktree ") == 1
    run(repo, BIN, "swarm", "1", "--once", "--no-full-access", status=1)
    assert len(events()) == 8


def test_model_selection(base):
    repo = repo_at(base, "model selection")
    custom = str(base / "launcher")
    for n in range(8):
        ticket(repo, f"selection {n}")
    for invalid in (["--claude", "opus:ultra"], ["--codex", "m:"], ["--omp", ":high"],
                    ["--unknown"], ["--note", "extra text"], ["--worker", "./missing"]):
        run(repo, BIN, "swarm", "1", "--once", *invalid, status=2)
    assert not events()
    run(repo, BIN, "swarm", "1", "--once", "--no-full-access", "--codex", "--omp", "provider/model:free",
        "--pi=provider/model:8b:high", "--claude", "sonnet:medium", "--claude", "opus",
        "--agy", "gemini:medium", "--worker", custom + ":custom:model", "--worker", "pi:legacy:high", "--shuffle")
    started = [(name, args) for kind, _, name, args, _, _ in events() if kind == "start"]
    assert sorted(started) == sorted([
        ("codex", ["exec"]),
        ("omp", ["-p", "--model", "provider/model:free"]),
        ("pi", ["-p", "--model", "provider/model:8b", "--thinking", "high"]),
        ("claude", ["-p", "--model", "sonnet", "--effort", "medium"]),
        ("claude", ["-p", "--model", "opus"]),
        ("launcher", ["--model", "custom:model"]),
        ("agy", ["--model", "gemini", "--effort", "medium", "-p"]),
        ("pi", ["-p", "--model", "legacy:high"]),
    ])


def test_full_access(base):
    repo = repo_at(base, "full access")
    custom = str(base / "launcher")
    for n in range(6):
        ticket(repo, f"full access {n}")
    for invalid in (["--full-access=yes"], ["--no-full-access=yes"],
                    ["--full-access", "--no-full-access"], ["--no-full-access", "--full-access"]):
        run(repo, BIN, "swarm", "1", "--once", *invalid, status=2)
    assert not events()
    env = native_profile_env(base)
    subprocess.run([BIN, "swarm", "1", "--once", "--codex", "--claude", "sonnet:high",
                    "--agy", "gemini", "--omp", "provider/m2", "--pi", "--worker", custom],
                   env=env, cwd=repo, stdin=subprocess.DEVNULL, capture_output=True, check=True, timeout=30)
    started = [(name, args) for kind, _, name, args, _, _ in events() if kind == "start"]
    assert sorted(started) == sorted([
        ("codex", ["exec", "--dangerously-bypass-approvals-and-sandbox"]),
        ("claude", ["-p", "--model", "sonnet", "--effort", "high", "--settings",
                    '{"skipDangerousModePermissionPrompt":true,"enableAllProjectMcpServers":true,'
                    '"permissions":{"denyInsteadOfPrompting":true}}',
                    "--dangerously-skip-permissions"]),
        ("agy", ["--model", "gemini", "--dangerously-skip-permissions", "-p"]),
        ("omp", ["-p", "--model", "provider/m2", "--auto-approve"]),
        ("pi", ["-p", "--approve"]),
        ("launcher", []),
    ])
    ticket(repo, "explicit full access")
    run(repo, BIN, "swarm", "1", "--once", "--full-access", "--no-full-access=", status=2)
    run(repo, BIN, "swarm", "1", "--once", "--full-access", "--full-access", "--codex")
    assert [e[3] for e in events() if e[0] == "start"][-1] == ["exec", "--dangerously-bypass-approvals-and-sandbox"]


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
    bad = [ticket(repo, "crash"), ticket(repo, "no completion")]
    good = ticket(repo, "healthy")
    held = ticket(repo, "held")
    run(repo, BIN, "claim", held, "--by", "another")
    blocked = ticket(repo, "blocked", bad[0])
    run(repo, BIN, "swarm", "2", "--once", "--pi", "--claude", status=1)
    assert show(repo, good)["status"] == "done"
    assert show(repo, held)["claimed_by"] == "another" and not show(repo, blocked)["available"]
    for tid in bad:
        info = show(repo, tid)
        assert info["status"] == "open" and not info["workspace_branch"]
        assert any(tid + ".log" in line for line in info["log"])
        assert (repo / info["title"]).exists()
    previous = events()
    run(repo, BIN, "swarm", "2", "--once", status=1)
    retries = [e for e in events()[len(previous):] if e[0] == "start"]
    assert sorted(e[1] for e in retries) == sorted(bad)
    assert all(Path(e[4]) == worker_tree(e[1]) for e in retries)
    run(repo, BIN, "swarm", "0", status=2)
    run(repo, BIN, "swarm", "1", "--worker", "unknown", status=2)


def test_project_git_policy(base):
    repo = repo_at(base, "project policy")
    remote = base / "topic remote.git"
    run(base, "git", "init", "--bare", "-q", str(remote))
    run(repo, "git", "remote", "add", "origin", str(remote))
    (repo / "AGENTS.md").write_text("Publish the ticket branch before closing.")
    run(repo, "git", "add", "AGENTS.md")
    run(repo, "git", "commit", "-qm", "Set project policy")
    before = run(repo, "git", "rev-parse", "HEAD")
    ids = [ticket(repo, "conflict A"), ticket(repo, "conflict B")]
    run(repo, BIN, "swarm", "2", "--once")
    assert run(repo, "git", "rev-parse", "HEAD") == before
    for tid, suffix in zip(ids, ("A", "B")):
        assert show(repo, tid)["status"] == "done"
        assert worker_tree(tid) == repo
        branch = "worker/" + tid
        assert run(remote, "git", "show", branch + ":shared") == "conflict " + suffix
    tid = ticket(repo, "release")
    run(repo, BIN, "swarm", "1", "--once", status=1)
    assert show(repo, tid)["status"] == "open" and "Project handoff" in run(repo, BIN, "show", tid)


def worker_tree(tid):
    return next(Path(e[4]) for e in events() if e[:2] == ["start", tid])


def test_store_and_wait_states(base):
    repo = repo_at(base, "shared store")
    other = base / "linked checkout"
    run(repo, "git", "worktree", "add", "-qb", "linked", str(other))
    nested = other / "nested"
    nested.mkdir()
    run(nested, BIN, "swarm", "1", "--once", status=1)
    store = os.path.relpath(repo / ".tickets", nested)
    run(nested, BIN, "--dir", store, "swarm", "1", "--once", status=1)
    run(nested, BIN, "swarm", "1", "--once", "--dir", ".", status=1)
    held = ticket(repo, "held")
    token = json.loads(run(repo, BIN, "claim", held, "--json"))["claim_token"]
    dependent = ticket(repo, "dependent", held)
    def watch(limit, sig):
        seed = ticket(repo, "start watching " + limit)
        p = subprocess.Popen([BIN, "swarm", limit, "--plain"], cwd=nested,
                             stderr=subprocess.PIPE, text=True)
        wait_for(lambda: show(repo, seed)["status"] == "done", "initial job never ran")
        time.sleep(2.4)
        p.send_signal(sig)
        _, err = p.communicate(timeout=10)
        assert p.returncode == 128 + sig, err
        return err
    assert "0 in progress | 1 of 1 slots free" in watch("1", signal.SIGHUP)
    err = watch("2", signal.SIGTERM)
    assert err.count("waiting for prerequisites") == 1, err
    assert dependent in err and f"-> {held}  coding  in progress by" in err and token not in err
    assert show(repo, dependent)["status"] == "open"
    run(repo, BIN, "done", held, "--token", token)
    run(nested, BIN, "swarm", "1", "--once")
    assert (worker_tree(dependent) / "dependent").is_file() and not (repo / "dependent").exists()
    run(other, "git", "switch", "--detach")
    run(other, BIN, "swarm", "1", "--once", status=1)


def test_dispatch_with_registered_worktree(base):
    repo = repo_at(base, "resume project")
    tree = base / "manually registered checkout"
    branch = "topic/part-one"
    run(repo, "git", "worktree", "add", "-qb", branch, str(tree))
    tid = ticket(repo, "continue implementation")
    token = json.loads(run(repo, BIN, "claim", tid, "--json"))["claim_token"]
    run(tree, BIN, "workspace", tid, "--token", token)
    run(tree, BIN, "release", tid, "--token", token, "--note", "Review unfinished first")
    (tree / "unfinished").write_text("keep my edits")
    env = dict(os.environ, TMUX_PANE="%1")
    subprocess.run([BIN, "swarm", "1", "--supervise", "tmux", "--once"], cwd=repo,
                   env=env, capture_output=True, check=True, timeout=30)
    assert show(repo, tid)["status"] == "done"
    assert run(tree, "git", "branch", "--show-current").strip() == branch
    assert worker_tree(tid) == repo
    assert (tree / "unfinished").read_text() == "keep my edits"
    assert not (tree / "continue implementation").exists()


def test_dispatch_with_unavailable_upstream(base):
    repo = repo_at(base, "offline")
    run(repo, "git", "remote", "add", "origin", str(base / "missing remote"))
    run(repo, "git", "config", "branch.main.remote", "origin")
    run(repo, "git", "config", "branch.main.merge", "refs/heads/main")
    run(repo, "git", "config", "branch.main.agenticketIntegration", "absent")
    tid = ticket(repo, "offline worker")
    run(repo, BIN, "swarm", "1", "--plain", "--once")
    assert worker_tree(tid) == repo
    assert show(repo, tid)["status"] == "done"
    assert run(repo, "git", "branch", "--format=%(refname:short)").splitlines() == ["main"]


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
    args = [BIN, "swarm", "2", "--supervise", "tmux", "--once", "--no-full-access", "--codex", "local:high",
            "--omp", "provider/m4", "--claude", "haiku", "--pi", "--antigravity", "gemini:high"]
    p = subprocess.run(args, cwd=repo, env=env, capture_output=True, timeout=30)
    assert p.returncode == 0, p.stderr
    starts = {name: (args, tree) for kind, _, name, args, tree, _ in events() if kind == "start"}
    codex_args, tree = starts.pop("codex")
    assert codex_args == ["-c",
                          'projects={' + json.dumps(tree) + '={trust_level="trusted"}}',
                          "--model", "local", "-c", 'model_reasoning_effort="high"']
    agy_args, tree = starts.pop("agy")
    assert agy_args == ["--settings", json.dumps({"trustedWorkspaces": [tree]}, separators=(",", ":")),
                        "--model", "gemini", "--effort", "high", "-i"]
    assert {name: args for name, (args, _) in starts.items()} == {
        "claude": ["--model", "haiku"], "omp": ["--model", "provider/m4"], "pi": []}
    profile = Path(os.environ["CLAUDE_CONFIG_DIR"]) / ".claude.json"
    assert not profile.exists()
    for i, tid in enumerate(ids):
        assert show(repo, tid)["status"] == "done"
        assert (worker_tree(tid) / f"interactive {i}").read_text() == "Use the revised title"
    deadline = time.monotonic() + 5
    while not all((worker_tree(tid) / ("after done " + tid)).exists() for tid in ids):
        assert time.monotonic() < deadline, "Completing a ticket interrupted project follow-up"
        time.sleep(.05)
    left = ticket(repo, "leave the session")
    p = subprocess.run(args, cwd=repo, env=env, capture_output=True, timeout=30)
    assert p.returncode == 1
    assert show(repo, left)["status"] == "open" and not show(repo, left)["workspace_branch"]


def native_profile_env(base):
    env = dict(os.environ, CODEX_HOME=str(base / "codex home"), PI_CODING_AGENT_DIR=str(base / "pi home"),
               XDG_CONFIG_HOME=str(base / "xdg"), CLAUDE_SECURESTORAGE_CONFIG_DIR=str(base / "login"))
    env["CHECK_NATIVE_PROFILE"] = json.dumps({key: env.get(key) for key in (
        "HOME", "CODEX_HOME", "PI_CODING_AGENT_DIR", "XDG_CONFIG_HOME",
        "CLAUDE_CONFIG_DIR", "CLAUDE_SECURESTORAGE_CONFIG_DIR")})
    return env


def test_native_full_access(base):
    repo = repo_at(base, "native full access")
    for i in range(5):
        ticket(repo, f"native full {i}")
    env = dict(native_profile_env(base), TMUX_PANE="%1")
    args = [BIN, "swarm", "5", "--supervise", "tmux", "--once", "--codex", "local", "--claude", "haiku",
            "--omp", "--pi", "--agy"]
    p = subprocess.run(args, cwd=repo, env=env, capture_output=True, timeout=30)
    assert p.returncode == 0, p.stderr
    starts = {name: args for kind, _, name, args, _, _ in events() if kind == "start"}
    assert starts["codex"][2:] == [
        "--model", "local", "-c", "notice.hide_full_access_warning=true",
        "-c", "notice.hide_rate_limit_model_nudge=true", "-c", "check_for_update_on_startup=false",
        "-c", "features.default_mode_request_user_input=false", "--dangerously-bypass-approvals-and-sandbox"]
    assert starts["claude"][0] == "--settings"
    assert starts["claude"][-3:] == ["--model", "haiku", "--dangerously-skip-permissions"]
    assert starts["pi"] == ["--approve"]
    assert starts["agy"][2:] == ["--dangerously-skip-permissions", "-i"]
    assert starts["omp"][::2] == ["--config", "--auto-approve"]
    overlay = Path(starts["omp"][1])
    assert overlay.parent.parent == base
    assert overlay.read_text() == "startup:\n  setupWizard: false\n  checkUpdate: false\nask:\n  enabled: false\n"


def test_claude_trust(base):
    repo = repo_at(base, "trust primary")
    linked = base / "trust linked checkout"
    run(repo, "git", "worktree", "add", "-qb", "linked", str(linked))
    profile_dir = base / "trust profile"
    profile_dir.mkdir()
    path = profile_dir / ".claude.json"
    other = {"hasTrustDialogAccepted": False, "tools": ["one"]}
    project = {"state": 1, "hasTrustDialogAccepted": False}
    seed = {"account": "preserved", "lspRecommendationDisabled": False,
            "projects": {"/other": other, str(repo): project}}
    path.write_text(json.dumps(seed))
    (profile_dir / "skills").mkdir()
    (profile_dir / "skills" / "sample").write_text("original")
    credentials = profile_dir / ".credentials.json"
    credentials.write_text("initial")
    (profile_dir / ".credentials.json.tmp").touch()
    (profile_dir / ".oauth_refresh.lock").mkdir()
    (profile_dir / ".oauth_refresh.lock.owner").touch()
    (profile_dir / ".storage-write.lock").mkdir()
    settings = profile_dir / "settings.json"
    settings.write_text('{"theme":"dark"}')
    for language in ("rust-analyzer", "ruby-lsp", "clangd", "gopls", "pyright-langserver",
                     "typescript-language-server", "csharp-ls", "jdtls", "kotlin-lsp",
                     "lua-language-server", "intelephense", "sourcekit-lsp"):
        server = base / language
        server.write_text("#!/bin/sh\nexit 1\n")
        server.chmod(0o755)
    profiles = base / "pane profiles"
    args = [BIN, "swarm", "10", "--supervise", "tmux", "--once", "--claude", "opus:high"]
    env = dict(os.environ, CLAUDE_CONFIG_DIR=str(profile_dir), TMUX_PANE="%1")
    ids = [ticket(repo, f"concurrent {i}") for i in range(10)]
    p = subprocess.Popen(args, cwd=linked, stderr=subprocess.PIPE,
                         env=dict(env, PANE_PROFILES=str(profiles), EXPECTED_STORAGE=str(profile_dir)))
    try:
        wait_for(lambda: sum(e[0] == "refreshed" for e in events()) == len(ids) or p.poll() is not None,
                 "panes did not observe the refresh")
        assert credentials.read_text() == "refreshed"
        login = profile_dir / "new login"
        login.write_text("signed in again")
        login.replace(credentials)
        _, err = p.communicate(timeout=30)
        assert p.returncode == 0, err
    finally:
        if p.poll() is None:
            p.send_signal(signal.SIGINT)
            p.communicate(timeout=10)
    assert all(show(repo, tid)["status"] == "done" for tid in ids)
    private = set(map(Path, profiles.read_text().splitlines()))
    assert len(private) == 10
    wait_for(lambda: not any(d.exists() for d in private), "temporary Claude profile leaked")
    assert path.read_text() == json.dumps(seed) and settings.read_text() == '{"theme":"dark"}'
    assert credentials.read_text() == "signed in again"
    assert (profile_dir / ".oauth_refresh.lock").is_dir() and (profile_dir / ".storage-write.lock").is_dir()
    # Default profile when CLAUDE_CONFIG_DIR is unset, also on first launch.
    fresh = base / "first home"
    fresh.mkdir()
    implicit = dict(env, HOME=str(fresh), EXPECTED_STORAGE="")
    del implicit["CLAUDE_CONFIG_DIR"]
    ticket(repo, "first launch")
    subprocess.run(args, cwd=repo, env=implicit, capture_output=True, check=True)
    assert not (fresh / ".claude.json").exists() and not (fresh / ".claude/settings.json").exists()
    # An explicit empty value selects the default login even with a custom
    # configuration directory. Resolve a relative override at the launch cwd.
    for override, expected in (("", ""), ("separate store", str(repo / "separate store"))):
        tid = ticket(repo, "separate store " + (override or "default"))
        subprocess.run(args, cwd=repo, env=dict(env, CLAUDE_SECURESTORAGE_CONFIG_DIR=override,
                                               EXPECTED_STORAGE=expected),
                       capture_output=True, check=True, timeout=30)
        assert show(repo, tid)["status"] == "done"
    path.write_text("{truncated")
    tid = ticket(repo, "keep unclaimed")
    p = subprocess.run(args, cwd=repo, env=env, capture_output=True, timeout=10)
    assert p.returncode == 1 and b"Claude workspace trust" in p.stderr
    assert path.read_text() == "{truncated" and show(repo, tid)["status"] == "open"


def test_claude_old_supervisor(base):
    # An installed upgrade can supply the next pane for a running supervisor.
    # Its packet predates the secure storage field and the mux has a stale one.
    repo = repo_at(base, "old supervisor")
    claude = repo / "claude"
    claude.write_text('#!/bin/sh\nset -eu\nprintf "%s" "$CLAUDE_SECURESTORAGE_CONFIG_DIR" > observed\n')
    claude.chmod(0o755)
    env = dict(os.environ, CLAUDE_SECURESTORAGE_CONFIG_DIR=str(base / "wrong account"))
    for profile in ("", str(base / "old profile")):
        prefix = ["CLAUDE_CONFIG_DIR=" + profile] if profile else ["-u", "CLAUDE_CONFIG_DIR"]
        fields = [str(repo / ".tickets"), env["PATH"], str(repo), "env", *prefix, "HOME=" + str(base),
                  str(claude), "prompt"]
        packet = b"\0".join(os.fsencode(s) for s in fields) + b"\0"
        path = base / "control"
        with socket.socket(socket.AF_UNIX) as server:
            server.settimeout(10)
            server.bind(str(path))
            server.listen()
            subprocess.run(["tmux", "new-window", "-c", str(repo), BIN, "swarm", "--pane-worker", str(path)],
                           cwd=repo, env=env, check=True, timeout=10)
            with server.accept()[0] as pane:
                pane.settimeout(10)
                pane.sendall(struct.pack("=I", len(packet)) + packet)
                assert pane.recv(1) == b"0"
        path.unlink()
        assert (repo / "observed").read_text() == profile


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
    # ls works before the layout is connected. Reject the first creation of each kind.
    if os.environ.get("REJECT_SPACE"):
        with window.with_suffix(".rejected").open("a") as rejected:
            print(args[1], file=rejected)
        print(json.dumps({"error": "Invalid folder"}))
        sys.exit(1)
    attempt = window.with_suffix("." + args[1])
    if not attempt.exists():
        attempt.write_text(json.dumps(args))
        print(json.dumps({"error": "This machine's layout is unavailable. Try again when it reconnects."}))
        sys.exit(1)
    if attempt.stat().st_size:
        assert json.loads(attempt.read_text()) == args
        attempt.write_text("")
    # A running desktop can have a different account environment from its client.
    os.environ["CLAUDE_CONFIG_DIR"] = str(window.parent / "desktop profile")
    os.environ["CLAUDE_SECURESTORAGE_CONFIG_DIR"] = str(window.parent / "stale login")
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
               EXPECTED_PROFILE=str(home / ".claude"), EXPECTED_STORAGE="")
    env.pop("CLAUDE_CONFIG_DIR")
    args = [BIN, "swarm", "1", "--herdr-desktop", "--once", "--claude", "haiku"]
    p = subprocess.run(args, cwd=repo, env=dict(env, REJECT_SPACE="1"), capture_output=True, timeout=10)
    assert p.returncode == 1 and b"Invalid folder" in p.stderr, p
    assert screen.with_suffix(".rejected").read_text().splitlines() == ["space.new"]
    assert show(repo, tid)["available"]
    for name in (title, "Window closed"):
        if name != title:
            tid = ticket(repo, name)
            env["CLOSE_WINDOW"] = "1"
            env["CLAUDE_CONFIG_DIR"] = env["EXPECTED_PROFILE"] = os.environ["CLAUDE_CONFIG_DIR"]
            env["CLAUDE_SECURESTORAGE_CONFIG_DIR"] = env["EXPECTED_STORAGE"] = str(base / "launcher's login")
        p = subprocess.run(args, cwd=repo, env=env, capture_output=True, timeout=30)
        assert p.returncode == 0, p.stderr
        assert show(repo, tid)["status"] == "done"
        assert (worker_tree(tid) / name).read_text() == "Use the revised title"
    assert not (base / "desktop profile" / ".claude.json").exists()
    extra = ticket(repo, "Window closed")
    p = subprocess.run([BIN, "swarm", "4", "--herdr-desktop", "--once", "--codex", "--claude",
                        "--omp", "--claude"], cwd=repo, env=env, capture_output=True, timeout=30)
    assert p.returncode == 0 and show(repo, extra)["status"] == "done", p.stderr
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
    env = dict(os.environ, HERDR_ENV="1", HERDR_WORKSPACE_ID="workspace", MOCK_HERDR_BAD=str(bad))
    args = [BIN, "swarm", "1", "--herdr", "--once"]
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


def test_blocked_start(base):
    repo = repo_at(base, "nothing ready")
    marker = repo / "tool-called"
    for name in ("herdr-app", "hc", "tmux", "herdr", "claude"):
        stub = repo / name
        stub.write_text('#!/bin/sh\ntouch "$MARKER"\nexit 1\n')
        stub.chmod(0o755)
    env = dict(os.environ, PATH=str(repo) + os.pathsep + os.environ["PATH"], MARKER=str(marker))

    def refuse(*flags):
        args = [BIN, "swarm", "7", "--claude", "sonnet:high", *flags]
        p = subprocess.run(args, cwd=repo, env=env, stdin=subprocess.DEVNULL,
                           text=True, capture_output=True, timeout=10)
        assert p.returncode == 1 and "cannot start" in p.stderr, p
        assert not marker.exists() and not events() and not p.stdout
        assert "dispatching from" not in p.stderr and "\x1b" not in p.stderr
        return p.stderr

    assert "No open tickets" in refuse("--plain", "--test")
    assert not (repo / ".tickets").exists()
    run(repo, BIN, "swarm", "--explain", "--isolated", status=2)
    run(repo, BIN, "swarm", "7", "--explain", status=2)
    root = run(repo, BIN, "add", "--type", "bug", "--title", "Fix rollback\x1b[2J", "--by", "reporter",
               "--depends-on", "").strip()
    first = run(repo, BIN, "add", "--type", "test", "--title", "Exercise rollback", "--depends-on", "").strip()
    owner = json.loads(run(repo, BIN, "claim", first, "--by", "tester", "--json"))["claim_token"]
    subprocess.run([BIN, "update", first, "--depends-on", root], cwd=repo,
                   env=dict(env, AGENTICKET_CLAIM_TOKEN=owner), capture_output=True, check=True)
    run(repo, BIN, "release", first, "--token", owner, "--blocked", "--note", "See failure report")
    assert any(f"[tester] updated depends_on to {root}" in line for line in show(repo, first)["log"])
    second = run(repo, BIN, "add", "--type", "test", "--title", "Sign off", "--depends-on", first).strip()
    isolated = run(repo, BIN, "add", "--type", "test", "--tag", "isolated",
                   "--title", "Measure", "--depends-on", root).strip()
    before = run(repo, BIN, "list", "--json")
    view = run(repo, BIN, "swarm", "--explain", "--test")
    assert f"All 2 blocked tickets depend on {root}" in view and "0 ready" in view, view
    assert f"-> {first}  ordinary tests  blocked, unclaimed" in view and second in view
    assert f"-> {root}  coding  ready, unclaimed  Fix rollback?[2J" in view
    assert "handed off by tester" in view and "filed by reporter" in view and isolated not in view
    for backend in ("--herdr-desktop", "--herdr", "--tmux", "--plain"):
        assert view in refuse("--test", backend)
    assert view in refuse("--test", "--plain", "--once")
    dedicated = refuse("--test", "--isolated", "--plain")
    assert "cannot start isolated tests" in dedicated and isolated in dedicated and root in dedicated
    assert first not in dedicated and second not in dedicated
    assert run(repo, BIN, "list", "--json") == before
    assert not any("claimed" in line for line in show(repo, second)["log"])

    # A coding prerequisite can itself depend on an isolated test. Follow it
    # through the other queue once even when two ordinary tickets share it.
    hardware = run(repo, BIN, "add", "--type", "test", "--tag", "isolated",
                   "--title", "Device check", "--depends-on", "").strip()
    run(repo, BIN, "update", root, "--depends-on", hardware, "--by", "coordinator")
    assert "cannot start coding" in refuse("--plain")
    detail = refuse("--test", "--plain")
    assert f"All 2 blocked tickets depend on {hardware}" in detail and "Further prerequisites" in detail
    assert detail.count(f"-> {hardware}  isolated tests  ready, unclaimed") == 1
    assert "dedicated runner" in detail and isolated not in detail
    token = json.loads(run(repo, BIN, "claim", hardware, "--by", "lab", "--json"))["claim_token"]
    claimed = refuse("--plain", "--test")
    assert "in progress by lab" in claimed and token not in claimed
    assert "ready, unclaimed" not in claimed and "Ready elsewhere" not in claimed
    run(repo, BIN, "done", hardware, "--token", token, "--note", "Device confirmed")
    token = json.loads(run(repo, BIN, "claim", root, "--by", "builder", "--json"))["claim_token"]
    assert "Other workers have claimed every ticket" in refuse("--plain")
    assert "in progress by builder" in refuse("--plain", "--test")
    run(repo, BIN, "done", root, "--token", token)
    assert "1 ready" in run(repo, BIN, "swarm", "--explain", "--test")
    assert "1 ready" in run(repo, BIN, "swarm", "--explain", "--test", "--isolated")
    assert not events() and show(repo, first)["available"]

    missing, cancelled = ticket(repo, "Lost"), ticket(repo, "Retired")
    run(repo, BIN, "update", first, "--depends-on", ",".join((root, missing, cancelled)))
    run(repo, BIN, "cancel", cancelled)
    (repo / ".tickets" / (missing + ".md")).unlink()
    detail = refuse("--test", "--plain")
    assert f"-> {missing}  missing" in detail and f"-> {cancelled}  coding  cancelled" in detail
    assert f"-> {root}" not in detail and "All 2 blocked tickets depend on" not in detail

    # One expired lease is enough to start. A finite run leaves unrelated
    # blockers visible and never takes the available dedicated measurement.
    retry = run(repo, BIN, "add", "--type", "test", "--title", "Resume", "--depends-on", "").strip()
    run(repo, BIN, "claim", retry, "--ttl", "1s", "--by", "previous")
    wait_for(lambda: show(repo, retry)["lease_expired"], "claim did not expire")
    detail = run(repo, BIN, "swarm", "--explain", "--test")
    assert f"{retry}  ready, expired claim" in detail and "in progress by previous" not in detail
    p = subprocess.run([BIN, "swarm", "7", "--test", "--plain", "--once"], cwd=repo,
                       text=True, capture_output=True, timeout=15)
    assert p.returncode == 0 and missing in p.stderr and cancelled in p.stderr, p
    assert show(repo, retry)["status"] == "done" and show(repo, isolated)["available"]
    assert [e[1] for e in events() if e[0] == "start"] == [retry]


def test_blocked_dashboard(base):
    repo = repo_at(base, "wait after work")
    repair = ticket(repo, "Fix keyboard")
    check = run(repo, BIN, "add", "--type", "test", "--title", "Keyboard test", "--depends-on", repair).strip()
    first = run(repo, BIN, "add", "--type", "test", "--title", "Other test", "--depends-on", "").strip()
    env = dict(os.environ, TERM="xterm-256color", TMUX_PANE="%1")
    p = TerminalSupervisor([BIN, "swarm", "7", "--test", "--supervise", "tmux"], cwd=repo,
                           env=env, dashboard=True)
    p.resize(22, 100)
    try:
        view = p.frame("1 done", "0 ready", "1 blocked", f"Waiting on {repair}", "Keyboard test",
                       f"-> {repair}  coding  ready, unclaimed  Fix keyboard", "agenticket swarm --explain --test")
        assert "Ready elsewhere   1 coding" in view and show(repo, first)["status"] == "done"
        token = json.loads(run(repo, BIN, "claim", repair, "--by", "builder", "--json"))["claim_token"]
        view = p.frame("1 done", "in progress by builder")
        assert token not in view and "ready, unclaimed" not in view and "Ready elsewhere" not in view
        p.resize(5, 40)
        view = p.frame(f"Blocked by {repair}", "Ctrl-C drain")
        assert all(len(line) <= 40 for line in view.splitlines())
        p.resize(22, 100)
        run(repo, BIN, "done", repair, "--token", token)
        view = p.frame("2 done", "Waiting for tickets")
        assert "Blocked" not in view and repair not in view
        assert show(repo, check)["status"] == "done"
        assert [e[1] for e in events() if e[0] == "start"] == [first, check]
    finally:
        p.close_terminal()


def test_live_dashboard(base):
    repo = repo_at(base, "dashboard")
    held = ticket(repo, "External assignment")
    run(repo, BIN, "claim", held, "--by", "external-worker")
    local = ticket(repo, "pause dashboard")
    queued = ticket(repo, "Queue " + "界" * 24, local)
    gate = base / "finish-worker"
    env = dict(os.environ, TERM="xterm-256color", TMUX_PANE="%1")
    p = TerminalSupervisor([BIN, "swarm", "2", "--supervise", "tmux", "--claude", "claude-haiku-5-5"],
                           cwd=repo, env=env, dashboard=True)
    p.resize(20, 100)
    try:
        view = p.frame("Running  1/2", "Haiku 5.5", "Waiting", "Queue  1", "Blocked", local, queued)
        assert "Ctrl-C stops dispatch" in view and "Ctrl-K cancels this swarm's workers" in view, view
        assert "no upstream" in view
        assert "external-worker" not in view and "External assignment" not in view
        rows = view.split("Queue  1")[0]
        assert local not in rows and queued not in rows and "0 failed" not in view
        assert re.search(r"pause dashboard +\d+s +Haiku 5\.5 +Waiting", view), view
        assert rows.count("pause dashboard") == 1 and "Finishing" not in view, view
        assert f"-> {local}  coding  waiting in this swarm  pause dashboard" in view, view
        assert "/tmp/" not in view and "assigned to" not in view
        p.resize(9, 32)
        view = p.frame("Running  1/2", "Blocked", local, "Ctrl-C drain", "Ctrl-K cancel")
        assert local not in view.split("Queue  1")[0]
        assert re.search(r"pause dashboard +[1-9]\d*s", view), view
        for line in view.splitlines():
            assert sum(2 if unicodedata.east_asian_width(c) in ("W", "F") else 1 for c in line) <= 32
        # The former shortcut must leave the running assignment and dispatch
        # intact so the supervisor can still start its dependent ticket.
        p.press(b"\x1c")
        p.resize(20, 100)
        gate.touch()
        view = p.frame("2 done", "Claimed by other workers", "external-worker", held)
        assert "Queue  " not in view
        assert show(repo, queued)["status"] == "done"
        run(repo, BIN, "done", held, "--token", show(repo, held)["claim_token"])
        p.frame("2 done", "Waiting for tickets")
    finally:
        gate.touch()
        p.press(b"\x03")
        p.wait(timeout=10)
        p.close_terminal()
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
            supervisors.append(TerminalSupervisor([BIN, "swarm", "4", "--plain"], cwd=repo))
            until = time.monotonic() + 10
            while len(events()) < count and time.monotonic() < until:
                time.sleep(.05)
            assert len(events()) == count, events()
        starts = events()
        assert len({e[1] for e in starts}) == 8
        assert all(Path(e[4]) == repo for e in starts)
        assert run(repo, "git", "worktree", "list", "--porcelain").count("worktree ") == 1
        assert json.loads(run(repo, BIN, "stats", "--json"))["in_progress"] == 8
        # Only the first swarm's workers and claims are cancelled.
        supervisors[0].press(b"\x0b")
        _, err = supervisors[0].communicate(timeout=10)
        assert supervisors[0].returncode == 130 and err.count(" returned") == 4, err
        for i, event in enumerate(starts):
            assert alive(event[-1]) == (i >= 4)
            assert show(repo, event[1])["status"] == ("open" if i < 4 else "in_progress")
        # The other supervisor can take the four returned tickets.
        gate.touch()
        until = time.monotonic() + 20
        while sum(show(repo, tid)["status"] == "done" for tid in ids) < 9 and time.monotonic() < until:
            time.sleep(.1)
        assert all(show(repo, tid)["status"] == "done" for tid in ids)
        assert sorted(e[1] for e in events() if e[0] == "start") == sorted(ids + [e[1] for e in starts[:4]])
    finally:
        gate.touch()
        for p in supervisors:
            p.close_terminal()
        gate.unlink()


def test_watch_drain(base):
    repo = repo_at(base, "watch")
    seed = ticket(repo, "initial job")
    p = subprocess.Popen([BIN, "swarm", "1"], cwd=repo, stdin=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        wait_for(lambda: show(repo, seed)["status"] == "done", "initial job never ran")
        time.sleep(2.4)
        assert p.poll() is None
        tid = ticket(repo, "hang")
        wait_for(lambda: any(e[1] == tid for e in events()), "missing worker", 10)
        pid = next(e[-1] for e in events() if e[1] == tid)
        queued = ticket(repo, "leave this queued")
        p.stdin.write("\x0b")  # Piped input must never cancel workers.
        p.stdin.flush()
        p.send_signal(signal.SIGQUIT)
        time.sleep(.5)
        assert p.poll() is None
        p.send_signal(signal.SIGINT)
        _, err = p.communicate(timeout=10)
        assert p.returncode == 130 and "continue to completion" in err and "Ctrl-K" not in err, err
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
        assert show(repo, tid)["status"] == "done" and (worker_tree(tid) / "hang").is_file()
        assert show(repo, queued)["status"] == "done"
    finally:
        (base / "finish-worker").unlink(missing_ok=True)
        if p.poll() is None:
            p.kill()
            p.wait()


HERDR = r"""#!/usr/bin/env python3
import json, os, subprocess, sys
from pathlib import Path
args = sys.argv[1:]
with open(os.environ["HERDR_CALLS"], "a") as f:
    print(json.dumps(args), file=f)
if args[:2] == ["tab", "create"]:
    print(json.dumps({"result": {"root_pane": {"pane_id": "w1:p2"}}}))
elif args[:2] == ["pane", "run"]:
    subprocess.run(["tmux", "new-window", "-c", os.getcwd(), "/bin/sh", "-c", args[3]], check=True)
elif args[:2] == ["pane", "get"]:
    state = json.loads(Path(os.environ["PANE_STATE"]).read_text())
    pane = {"pane_id": args[2], "agent": state["agent"], "agent_status": state["status"],
            "focused": state["focused"],
            "agent_session": {"agent": state["agent"], "kind": "id", "source": "herdr:" + state["agent"],
                              "value": state["session"]}}
    print(json.dumps({"id": "1", "result": {"pane": pane, "type": "pane_info"}}))
elif args[:2] not in (["pane", "report-agent"], ["pane", "report-metadata"], ["pane", "release-agent"],
                      ["agent", "prompt"]):
    sys.exit(7)
"""


def alive(pid):
    try:
        state = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[0]
    except OSError:
        return False
    return state != "Z"


def wait_for(predicate, message, seconds=15):
    deadline = time.monotonic() + seconds
    while not predicate():
        assert time.monotonic() < deadline, message
        time.sleep(.05)


class HerdrSession:
    """A supervisor in Herdr TUI mode with one lingering worker session."""

    def __init__(self, base, name, title, agent, **settings):
        self.repo = repo_at(base, name)
        remote = base / (name + ".git")
        run(base, "git", "init", "-q", "--bare", str(remote))
        run(self.repo, "git", "remote", "add", "origin", str(remote))
        run(self.repo, "git", "push", "-qu", "origin", "main")
        herdr = base / "herdr"
        herdr.write_text(HERDR)
        herdr.chmod(0o755)
        self.calls = base / (name + " herdr calls")
        self.state = base / (name + " pane state")
        self.agent = agent
        self.set("working")
        self.tid = ticket(self.repo, title)
        env = dict(os.environ, HERDR_ENV="1", HERDR_WORKSPACE_ID="workspace", HERDR_CALLS=str(self.calls),
                   PANE_STATE=str(self.state), AGENTICKET_SWARM_IDLE_GRACE="1",
                   AGENTICKET_SWARM_POLL_INTERVAL="0.1", AGENTICKET_SWARM_CLOSE_CAP="60")
        env.update(settings)
        self.supervisor = subprocess.Popen([BIN, "swarm", "1", "--supervise", "herdr", "--once"], cwd=self.repo,
                                           env=env, stdin=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        wait_for(lambda: show(self.repo, self.tid)["status"] == "done" and
                 any(e[0] == "background" for e in events()), "the worker did not complete its ticket")
        self.harness = next(e[5] for e in events() if e[0] == "start" and e[1] == self.tid)
        self.background = next(e[5] for e in events() if e[0] == "background" and e[1] == self.tid)
        wait_for(lambda: self.called("pane", "release-agent"), "the pane was not returned to Herdr")

    def set(self, status, focused=False):
        self.state.write_text(json.dumps({"status": status, "focused": focused, "agent": self.agent,
                                          "session": "session-" + self.agent}))

    def called(self, *prefix):
        lines = self.calls.read_text().splitlines() if self.calls.exists() else []
        return [args for args in map(json.loads, lines) if args[:len(prefix)] == list(prefix)]

    def finish(self):
        _, err = self.supervisor.communicate(timeout=20)
        log = next(Path(os.environ["TMPDIR"]).glob(f"agenticket-swarm-*/{self.tid}.log")).read_text()
        return self.supervisor.returncode, err, log

    def stop(self):
        if self.supervisor.poll() is None:
            self.supervisor.kill()
            self.supervisor.wait()
        for pid in (getattr(self, "harness", None), getattr(self, "background", None)):
            if pid and alive(pid):
                os.kill(pid, signal.SIGKILL)


def test_herdr_session_close(base):
    session = HerdrSession(base, "herdr close", "linger without a record", "claude")
    try:
        assert session.called("pane", "release-agent") == [
            ["pane", "release-agent", "w1:p2", "--source", "agenticket", "--agent", "codex"]]
        # A working or blocked session is never closed, however long it waits.
        for status, focused in (("working", False), ("blocked", False), ("unknown", False)):
            session.set(status, focused)
            time.sleep(1.6)
            assert session.supervisor.poll() is None, (status, focused)
            assert alive(session.harness) and alive(session.background), (status, focused)
            assert not session.called("agent", "prompt")
        # Focus does not keep a session: with one worker its tab always stays selected.
        session.set("idle", True)
        status, err, log = session.finish()
        assert status == 0, err
        reminder = (f"agenticket swarm: ticket {session.tid} is done in the ticket store, but origin/main still "
                    f"records it as missing. Publish the ticket record now with 'agenticket publish {session.tid} "
                    "--push', adding --author \"Name <email>\" if the project requires a Git identity, then stop.")
        assert session.called("agent", "prompt") == [["agent", "prompt", "w1:p2", reminder]], (session.called("agent"), log)
        assert f"warning: ticket {session.tid} is done in the ticket store, but origin/main still records it " \
               "as missing" in log, log
        assert f"warning: {session.tid} completed, but its ticket record is not published upstream" in err, err
        assert "session claude session-claude | resume with: claude --resume session-claude" in log, log
        assert "session closed after 1s idle" in log, log
        wait_for(lambda: not alive(session.harness) and not alive(session.background),
                 "the harness or its background tool survived the close", 5)
    finally:
        session.stop()


def test_herdr_session_published(base):
    session = HerdrSession(base, "herdr published", "linger published", "codex")
    try:
        session.set("done")
        status, err, log = session.finish()
        assert status == 0, err
        assert not session.called("agent", "prompt")
        assert "warning" not in log and "warning" not in err, (log, err)
        assert "resume with: codex resume session-codex" in log, log
        wait_for(lambda: not alive(session.harness) and not alive(session.background),
                 "the harness or its background tool survived the close", 5)
    finally:
        session.stop()


def test_herdr_session_cap(base):
    session = HerdrSession(base, "herdr cap", "linger past the cap", "omp", AGENTICKET_SWARM_CLOSE_CAP="2")
    try:
        status, err, log = session.finish()
        assert status == 0, err
        assert "freed the slot and left the session open" in log, log
        assert "session omp session-omp" in log, log
        assert not session.called("agent", "prompt")
        # 'F' leaves the session running until the harness exits on its own.
        time.sleep(.5)
        assert alive(session.harness) and alive(session.background)
        os.kill(session.harness, signal.SIGTERM)
        wait_for(lambda: not alive(session.background), "the orphaned background tool survived", 5)
    finally:
        session.stop()


DESKTOP_APP = r"""#!/usr/bin/env python3
import json, os, subprocess, sys
from pathlib import Path
args = sys.argv[1:]
with open(os.environ["HERDR_CALLS"], "a") as f:
    print(json.dumps(["herdr-app", *args]), file=f)
state = json.loads(Path(os.environ["PANE_STATE"]).read_text())
if args == ["ls"]:
    pass
elif args == ["status"]:
    if not state["window"]: sys.exit(1)
    print(json.dumps({"space": "swarm-space", "agent": "t-worker" if state["focused"] else "t-other"}))
elif args[:2] == ["do", "tab.new"]:
    command = json.loads(args[args.index("--argv") + 1])
    subprocess.run(["tmux", "new-window", "-c", args[args.index("--folder") + 1], *command], check=True)
    print('{"terminal":"t-worker"}')
else:
    sys.exit(2)
"""

DESKTOP_CORE = r"""#!/usr/bin/env python3
import json, os, sys
from pathlib import Path
args = sys.argv[1:]
with open(os.environ["HERDR_CALLS"], "a") as f:
    print(json.dumps(["hc", *args]), file=f)
if args == ["get", "t-supervisor", "--json"]:
    print('{"labels":{"herdr.space":"swarm-space"}}')
elif args == ["get", "t-worker", "--json"]:
    state = json.loads(Path(os.environ["PANE_STATE"]).read_text())
    print(json.dumps({"address": "t-worker", "state": "live", "status": {"app": "codex", "state": state["status"]}}))
elif args[:2] not in (["send", "t-worker"], ["kill", "t-worker"]):
    sys.exit(2)
"""


class DesktopSession(HerdrSession):
    """A supervisor in Herdr Desktop mode with one lingering worker session."""

    def __init__(self, base, name, title, **settings):
        self.repo = repo_at(base, name)
        remote = base / (name + ".git")
        run(base, "git", "init", "-q", "--bare", str(remote))
        run(self.repo, "git", "remote", "add", "origin", str(remote))
        run(self.repo, "git", "push", "-qu", "origin", "main")
        stubs = base / (name + " stubs")
        stubs.mkdir()
        for exe, text in (("herdr-app", DESKTOP_APP), ("hc", DESKTOP_CORE)):
            (stubs / exe).write_text(text)
            (stubs / exe).chmod(0o755)
        self.calls = base / (name + " herdr calls")
        self.state = base / (name + " pane state")
        self.set("working")
        self.tid = ticket(self.repo, title)
        if title == "linger blocked":
            run(self.repo, "git", "add", "-f", ".tickets/" + self.tid + ".md")
            run(self.repo, "git", "commit", "-qm", "Open assignment")
            run(self.repo, "git", "push", "-q")
        env = dict(os.environ, HC_TERMINAL_ID="t-supervisor", HERDR_CALLS=str(self.calls),
                   PANE_STATE=str(self.state), PATH=str(stubs) + os.pathsep + os.environ["PATH"],
                   AGENTICKET_SWARM_IDLE_GRACE="1", AGENTICKET_SWARM_POLL_INTERVAL="0.1",
                   AGENTICKET_SWARM_CLOSE_CAP="60")
        env.update(settings)
        self.supervisor = TerminalSupervisor([BIN, "swarm", "1", "--supervise", "herdr-desktop", "--once", "--codex"],
                                             cwd=self.repo, env=env)
        expected = "open" if title == "linger blocked" else "done"
        wait_for(lambda: show(self.repo, self.tid)["status"] == expected and
                 any(e[0] == "background" and e[1] == self.tid for e in events()),
                 "the worker did not complete its ticket")
        self.harness = next(e[5] for e in events() if e[0] == "start" and e[1] == self.tid)
        self.background = next(e[5] for e in events() if e[0] == "background" and e[1] == self.tid)

    def set(self, status, focused=False, window=True):
        self.state.write_text(json.dumps({"status": status, "focused": focused, "window": window}))

    def stop(self):
        try:
            self.supervisor.close_terminal()
        finally:
            super().stop()


def test_desktop_session_close(base):
    session = DesktopSession(base, "desktop close", "linger without a record")
    try:
        # A working session is never closed, however long it waits.
        for status, focused in (("working", False), ("unknown", False)):
            session.set(status, focused)
            time.sleep(1.6)
            assert session.supervisor.poll() is None, (status, focused)
            assert alive(session.harness) and alive(session.background), (status, focused)
            assert not session.called("hc", "send")
        session.set("idle", window=False)
        status, err, log = session.finish()
        assert status == 0, err
        sends = session.called("hc", "send")
        assert len(sends) == 1 and sends[0][2] == "t-worker", sends
        assert f"Publish the ticket record now with 'agenticket publish {session.tid} --push'" in sends[0][3]
        assert "session closed" in log, log
        assert session.called("hc", "kill", "t-worker"), session.called("hc")
        wait_for(lambda: not alive(session.harness) and not alive(session.background),
                 "the harness or its background tool survived the close", 5)
    finally:
        session.stop()


def test_desktop_session_focused(base):
    # With one worker the window keeps its tab selected; the session must still close.
    session = DesktopSession(base, "desktop focused", "linger on screen")
    try:
        session.set("idle", True)
        status, err, log = session.finish()
        assert status == 0, err
        assert "session closed after 1s idle" in log, log
        assert session.called("hc", "kill", "t-worker"), session.called("hc")
        wait_for(lambda: not alive(session.harness) and not alive(session.background),
                 "the harness or its background tool survived the close", 5)
    finally:
        session.stop()


def test_desktop_session_slot(base):
    # A finished worker waits for its session to close without holding the slot.
    session = DesktopSession(base, "desktop slot", "linger holding no slot", AGENTICKET_SWARM_IDLE_GRACE="60",
                             AGENTICKET_SWARM_CLOSE_CAP="6")
    harnesses = []
    try:
        session.set("idle", True)
        tid = ticket(session.repo, "linger next")
        wait_for(lambda: show(session.repo, tid)["status"] == "done" and
                 any(e[0] == "background" and e[1] == tid for e in events()),
                 "the next worker did not start while the first session lingered")
        harnesses = [e[5] for e in events() if e[0] in ("start", "background") and e[1] == tid]
        assert alive(session.harness) and alive(session.background)
        assert not session.called("hc", "kill"), session.called("hc")
        status, err, _ = session.finish()
        assert status == 0, err
    finally:
        session.stop()
        for pid in harnesses:
            if alive(pid):
                os.kill(pid, signal.SIGKILL)


def test_blocked_dependency(base):
    repo = repo_at(base, "prerequisite handoff")
    (repo / ".agenticket-require-completion").touch()
    tid = ticket(repo, "blocked on prerequisite")
    run(repo, BIN, "swarm", "1", "--plain", "--once")
    finished = show(repo, tid)
    assert finished["status"] == "done"
    dep, = finished["depends_on"]
    assert show(repo, dep)["status"] == "done"
    assert [e[1] for e in events() if e[0] == "start"] == [tid, dep, tid]


def test_blocked_worker(base):
    session = DesktopSession(base, "desktop handoff", "linger blocked")
    try:
        # An older open record upstream does not contain this handoff.
        queued = ticket(session.repo, "next assignment")
        wait_for(lambda: show(session.repo, queued)["status"] == "done",
                 "an explicit final handoff consumed the only slot")
        assert alive(session.harness) and not session.called("hc", "kill")
        session.set("idle")
        status, err, log = session.finish()
        assert status == 0 and "handed off" in err, (err, log)
        assert show(session.repo, session.tid)["status"] == "open"
        assert "Device unavailable" in run(session.repo, BIN, "show", session.tid)
        assert [e[1] for e in events() if e[0] == "start"] == [session.tid, queued]
        assert "blocked handoff" in log
    finally:
        session.stop()


def check_drain(base, repo, env, flags):
    gate = base / "finish-worker"
    env = dict(env, HERDR_CALLS=str(repo / "calls"))
    kind = "test" if "--test" in flags else "task"
    def add(title):
        return run(repo, BIN, "add", "--type", kind, "--title", title, "--depends-on", "").strip()
    tid = add("stop drain")
    p = TerminalSupervisor([BIN, "swarm", "1", *flags], cwd=repo, env=env)
    try:
        wait_for(lambda: any(e[:2] == ["background", tid] for e in events()), "worker did not launch")
        harness, child = [e[-1] for e in events() if e[1] == tid]
        token = show(repo, tid)["claim_token"]
        queued = add("leave queued")
        p.press(b"\x03")
        _, err = p.communicate(timeout=5)
        assert p.returncode == 130 and "1 assigned ticket(s) continue to completion" in err, err
        assert "Ctrl-C stops dispatch" in err and "Ctrl-K cancels" in err and "cancelling" not in err, err
        assert alive(harness) and alive(child)
        info = show(repo, tid)
        assert info["status"] == "in_progress" and info["claim_token"] == token
        gate.touch()
        wait_for(lambda: show(repo, tid)["status"] == "done" and not alive(harness), "worker did not finish")
        assert not alive(child)
        assert show(repo, queued)["available"] and not any(e[1] == queued for e in events())
        assert not any("claimed" in line for line in show(repo, queued)["log"])
    finally:
        p.close_terminal()
        gate.unlink(missing_ok=True)


def test_supervisor_keys(base):
    assert re.findall(r"Ctrl-.", run(base, BIN, "swarm", "--help")) == ["Ctrl-C", "Ctrl-K"]
    stubs = base / "cancel stubs"
    stubs.mkdir()
    for exe, text in (("herdr", HERDR), ("herdr-app", DESKTOP_APP), ("hc", DESKTOP_CORE)):
        (stubs / exe).write_text(text)
        (stubs / exe).chmod(0o755)
    for mode in ("plain", "herdr-desktop", "herdr", "tmux", "crash"):
        repo = repo_at(base, "cancel " + mode)
        (repo / ".agenticket-require-completion").touch()
        state = repo / "state"
        state.write_text(json.dumps({"window": True, "focused": False, "agent": "codex",
                                     "session": "cancel", "status": "working"}))
        env = dict(os.environ, PATH=str(stubs) + os.pathsep + os.environ["PATH"], TMUX_PANE="%1",
                   HERDR_WORKSPACE_ID="workspace", HERDR_CALLS=str(repo / "calls"), PANE_STATE=str(state),
                   HC_TERMINAL_ID="t-supervisor")
        flags = ["--plain"] if mode in ("plain", "crash") else ["--supervise", mode]
        if mode != "crash":
            drain_flags = [*flags, "--test", "--claude"] if mode == "herdr-desktop" else flags
            check_drain(base, repo_at(base, "drain " + mode), env, drain_flags)
        if mode == "herdr-desktop":
            flags.extend(("--test", "--omp"))
            tid = run(repo, BIN, "add", "--type", "test", "--title", "stop test", "--depends-on", "").strip()
        else:
            tid = ticket(repo, "stop stubborn" if mode == "plain" else "stop worker")
        p = TerminalSupervisor([BIN, "swarm", "1", "--once", *flags], cwd=repo, env=env)
        try:
            wait_for(lambda: p.poll() is not None or any(e[:2] == ["background", tid] for e in events()),
                     f"{mode} worker did not launch")
            assert p.poll() is None, (mode, p.stderr.read())
            harness, child = [e[-1] for e in events() if e[1] == tid]
            token = show(repo, tid)["claim_token"]
            if mode != "herdr-desktop":
                tree = base / ("work " + mode)
                run(repo, "git", "worktree", "add", "-qb", "agent/wip", str(tree))
                run(tree, BIN, "workspace", tid, "--token", token)
                (tree / "unfinished").write_text("keep this")
            run(repo, BIN, "comment", tid, "Preserve my checkpoint")
            if mode == "crash":
                os.kill(harness, signal.SIGKILL)
            else:
                p.press(b"\x0b")
            _, err = p.communicate(timeout=10)
            assert p.returncode == (1 if mode == "crash" else 130), (mode, err)
            assert ("cancelling 1 worker(s)" in err) == (mode != "crash"), err
            assert not alive(harness) and not alive(child), (mode, err)
            info = show(repo, tid)
            assert info["status"] == "open" and info["available"] and not info["claimed_by"], (mode, err)
            handoff = json.loads(run(repo, BIN, "claim", tid, "--json"))["handoff"]
            assert handoff["reason"] == ("worker_exit" if mode == "crash" else "interrupted")
            assert handoff["last_note"].endswith("Preserve my checkpoint"), handoff
            if mode != "herdr-desktop":
                assert handoff["branch"] == "agent/wip" and (tree / "unfinished").read_text() == "keep this"
            else:
                assert '["hc", "kill", "t-worker"]' in (repo / "calls").read_text()
        finally:
            p.close_terminal()


def test_drain_finishing(base):
    session = DesktopSession(base, "drain finishing", "linger published")
    try:
        session.supervisor.press(b"\x03")
        status, err, _ = session.finish()
        assert status == 130 and "continue to completion" in err, err
        assert alive(session.harness) and alive(session.background)
        assert not session.called("hc", "kill")
        session.set("idle")
        wait_for(lambda: session.called("hc", "kill", "t-worker") and not alive(session.background),
                 "normal idle cleanup stopped when the supervisor exited")
        assert show(session.repo, session.tid)["status"] == "done"
    finally:
        session.stop()


def test_cancel_finished(base):
    session = DesktopSession(base, "cancel finishing", "linger published", AGENTICKET_SWARM_POLL_INTERVAL="30")
    try:
        record = session.repo / ".tickets" / (session.tid + ".md")
        saved = record.read_bytes()
        session.supervisor.press(b"\x0b")
        status, err, _ = session.finish()
        assert status == 130 and " returned" not in err, err
        assert record.read_bytes() == saved and show(session.repo, session.tid)["status"] == "done"
        assert not alive(session.harness) and not alive(session.background)
        assert session.called("hc", "kill", "t-worker")
    finally:
        session.stop()


def test_cancel_startup(base):
    # Stop while the launcher is stuck and while waiting for a pane connection.
    for label, action in (("slow launch", "exec sleep 30"), ("no pane", "exit 0")):
        check_cancel_startup(repo_at(base, label), action)


def check_cancel_startup(repo, action):
    mux = repo / "tmux"
    mux.write_text(f'#!/bin/sh\ncase "$1" in display-message) echo session;; new-window) touch launched; {action};; esac\n')
    mux.chmod(0o755)
    tid = ticket(repo, "no worker yet")
    env = dict(os.environ, PATH=str(repo) + os.pathsep + os.environ["PATH"], TMUX_PANE="%1")
    p = TerminalSupervisor([BIN, "swarm", "1", "--supervise", "tmux"], cwd=repo, env=env)
    try:
        wait_for((repo / "launched").exists, "missing window request")
        queued = ticket(repo, "never dispatch")
        time.sleep(.1)
        p.press(b"\x0b")
        _, err = p.communicate(timeout=4)
        assert p.returncode == 130 and show(repo, tid)["available"], err
        assert not events() and not any("claimed" in line for line in show(repo, queued)["log"])
    finally:
        p.close_terminal()


def test_cancel_ownership(base):
    repo = repo_at(base, "ownership")
    first, second, third = [ticket(repo, "hang " + x) for x in ("finished", "reclaimed", "blocked")]
    p = TerminalSupervisor([BIN, "swarm", "3", "--plain"], cwd=repo)
    try:
        wait_for(lambda: len(events()) == 3, "missing workers")
        run(repo, BIN, "done", first, "--token", show(repo, first)["claim_token"])
        run(repo, BIN, "claim", second, "--force", "--by", "replacement")
        run(repo, BIN, "release", third, "--token", show(repo, third)["claim_token"],
            "--blocked", "--note", "Device unavailable")
        records = [repo / ".tickets" / (tid + ".md") for tid in (first, second, third)]
        saved = [record.read_bytes() for record in records]
        p.press(b"\x0b")
        _, err = p.communicate(timeout=10)
        assert p.returncode == 130 and " returned" not in err, err
        assert all(not alive(e[-1]) for e in events())
        assert saved == [record.read_bytes() for record in records]
    finally:
        p.close_terminal()


def test_waiting_workers(base):
    gate = base / "finish-worker"
    stubs = base / "waiting stubs"
    stubs.mkdir()
    for exe, text in (("herdr", HERDR), ("herdr-app", DESKTOP_APP), ("hc", DESKTOP_CORE)):
        (stubs / exe).write_text(text)
        (stubs / exe).chmod(0o755)
    for mode in ("herdr-desktop", "herdr", "tmux", "plain"):
        repo = repo_at(base, "waiting " + mode)
        calls = repo / "calls"
        state = repo / "state"
        state.write_text(json.dumps({"window": True, "focused": False, "agent": "claude",
                                     "session": "waiting", "status": "idle" if mode == "herdr-desktop" else "blocked"}))
        env = dict(os.environ, PATH=str(stubs) + os.pathsep + os.environ["PATH"], TMUX_PANE="%1",
                   HERDR_WORKSPACE_ID="workspace", HERDR_CALLS=str(calls), PANE_STATE=str(state),
                   HC_TERMINAL_ID="t-supervisor", AGENTICKET_SWARM_IDLE_GRACE="0.2",
                   AGENTICKET_SWARM_POLL_INTERVAL="0.05", AGENTICKET_SWARM_CLOSE_CAP="0.8")
        flags = ["--supervise", mode, "--claude"] if mode != "plain" else [
            "--plain", "--codex", "--omp", "--pi", "--claude", "--agy", "--worker", str(base / "launcher")]
        limit = 1 if mode != "plain" else 6
        ids = {ticket(repo, f"pause {i}") for i in range(limit)}
        p = subprocess.Popen([BIN, "swarm", str(limit), "--once", *flags], cwd=repo, env=env,
                             stdin=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        try:
            wait_for(lambda: {e[1] for e in events() if e[0] == "released" and e[1] in ids} == ids,
                     f"{mode} did not reach the simulated rate limit")
            queued = ticket(repo, "next assignment")
            # Cross both the interactive cleanup cap and a full dispatcher scan.
            time.sleep(2.5)
            assert show(repo, queued)["status"] == "open", (mode, events())
            if calls.exists():
                assert all('"send"' not in line and '"prompt"' not in line and '"kill"' not in line
                           for line in calls.read_text().splitlines())
            gate.touch()
            _, err = p.communicate(timeout=15)
            assert p.returncode == 0, (mode, err)
            assert all(show(repo, tid)["status"] == "done" for tid in ids | {queued})
            assert {e[1] for e in events() if e[0] == "resumed" and e[1] in ids} == ids
            starts = [e[1] for e in events() if e[0] == "start" and Path(e[4]) == repo]
            assert sorted(starts) == sorted(ids | {queued})
        finally:
            gate.touch()
            if p.poll() is None:
                p.send_signal(signal.SIGINT)
                p.communicate(timeout=10)
            gate.unlink()


def test_desktop_session_cap(base):
    session = DesktopSession(base, "desktop cap", "linger past the cap", AGENTICKET_SWARM_CLOSE_CAP="2")
    try:
        status, err, log = session.finish()
        assert status == 0, err
        assert "freed the slot and left the session open" in log, log
        # The tab keeps its session: no kill, and the harness keeps running.
        assert not session.called("hc", "kill") and not session.called("hc", "send")
        time.sleep(.5)
        assert alive(session.harness) and alive(session.background)
        os.kill(session.harness, signal.SIGTERM)
        wait_for(lambda: not alive(session.background), "the orphaned background tool survived", 5)
    finally:
        session.stop()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="agenticket swarm test ") as temp:
        base = Path(temp)
        os.environ["TMPDIR"] = temp
        for key in ("AGENTICKET_DIR", "AGENTICKET_AGENT", "CLAUDE_SECURESTORAGE_CONFIG_DIR"):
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
        tests = (test_native_sessions, test_native_full_access, test_claude_trust, test_claude_old_supervisor,
                     test_desktop_sessions, test_rotation,
                     test_model_selection, test_full_access, test_model_preflight, test_failures, test_project_git_policy,
                     test_store_and_wait_states, test_dispatch_with_registered_worktree, test_dispatch_with_unavailable_upstream, test_terminal_helpers,
                     test_herdr_session_close, test_herdr_session_published, test_herdr_session_cap,
                     test_desktop_session_close, test_desktop_session_focused, test_desktop_session_slot,
                     test_desktop_session_cap, test_blocked_dependency, test_blocked_worker, test_waiting_workers,
                     test_blocked_start, test_blocked_dashboard, test_live_dashboard,
                     test_shared_capacity, test_competing_supervisors, test_watch_drain,
                     test_supervisor_keys, test_drain_finishing, test_cancel_finished, test_cancel_startup, test_cancel_ownership)
        if sys.argv[2:]:
            by_name = {test.__name__: test for test in tests}
            tests = [by_name[name] for name in sys.argv[2:]]
        for test in tests:
            os.environ["EVENTS"] = str(base / (test.__name__ + ".log"))
            test(base)
    print("Swarm integration tests passed")
