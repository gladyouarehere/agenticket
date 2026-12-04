#!/usr/bin/env bash
set -euo pipefail

BIN="${1:-./agenticket}"
if [[ ! -x "$BIN" ]]; then
  echo "FAIL: binary not executable: $BIN" >&2
  exit 1
fi
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
TMP="$(cd "$TMP" && pwd -P)"
unset AGENTICKET_DIR AGENTICKET_AGENT

PASS=0
fail() {
  echo "FAIL: $*" >&2
  exit 1
}
pass() {
  PASS=$((PASS + 1))
  echo "PASS: $*"
}

json_field() {
  python3 -c '
import json, sys
d = json.load(sys.stdin)
for k in sys.argv[1:]:
    if k.isdigit():
        d = d[int(k)]
    else:
        d = d[k]
if isinstance(d, bool):
    print("true" if d else "false")
elif d is None:
    print("null")
else:
    print(d)
' "$@"
}

expect_error() {
  local output status=0
  output="$("$BIN" "$@" --json 2>&1)" || status=$?
  [[ "$status" == 1 ]] || fail "$*: expected exit 1, got $status"
  [[ "$(printf '%s' "$output" | json_field ok)" == "false" ]] ||
    fail "$*: expected a JSON error, got $output"
}

overview_matches() (
  cd "$1"
  python3 - <("$BIN" list --all --json) <("$BIN" list --json) <<'PY'
import html
import json
import re
import sys
from pathlib import Path

def read_list(path):
    with open(path) as stream:
        return json.load(stream)

active = read_list(sys.argv[2])
closed = [t for t in read_list(sys.argv[1]) if t["status"] in ("done", "cancelled")]
sections = Path("TICKETS.md").read_text().split("## Closed tickets\n")
assert len(sections) == 2, "missing closed ticket section"
for section, tickets in zip(sections, (active, closed)):
    actual = []
    for line in section.splitlines():
        if not line.startswith("| ["):
            continue
        link, status, priority, kind, title, _ = [
            html.unescape(cell.strip()) for cell in line[1:-1].split("|")
        ]
        ticket_id = re.fullmatch(r"\[([-\w]+)\]\(\.tickets/\1\.md\)", link)[1]
        assert Path(f".tickets/{ticket_id}.md").is_file(), link
        actual.append((ticket_id, status, priority, kind, title))
    expected = [tuple(t[k] for k in ("id", "status", "priority", "type", "title")) for t in tickets]
    assert actual == expected, (actual, expected)
PY
)

# 1. Init & .gitignore
mkdir -p "$TMP/repo/sub/deep"
(cd "$TMP/repo" && "$BIN" init --json) | python3 -m json.tool >/dev/null
[[ -d "$TMP/repo/.tickets" ]] || fail "init did not create .tickets"
[[ -f "$TMP/repo/.tickets/.gitignore" ]] || fail "init did not create .gitignore"
grep -qx 'No active tickets\.' "$TMP/repo/TICKETS.md" || fail "init omitted the empty overview"
pass "init creates .tickets and .gitignore"

# 2. Add via flags and via piped JSON
ID1="$(cd "$TMP/repo" && "$BIN" add --depends-on '' --type bug --priority high --title 'Crash on "empty" input' --body $'Line 1\nLine 2\n\n## Log\nNot a real log' --tag parser,crash --by agent-1)"
[[ "$ID1" == tk-* ]] || fail "unexpected id: $ID1"

JSON2="$(cd "$TMP/repo/sub/deep" && printf '{"depends_on":[],"type":"idea","priority":"low","title":"Add dark mode \\u2713","body":"Nice to have\\nmultiline","tags":["ui","ux"],"by":"agent-2"}' | "$BIN" add --json)"
ID2="$(printf '%s' "$JSON2" | json_field id)"
[[ "$(printf '%s' "$JSON2" | json_field type)" == "idea" ]] || fail "json input type mismatch"
[[ "$(printf '%s' "$JSON2" | json_field priority)" == "low" ]] || fail "json input priority mismatch"
[[ "$(printf '%s' "$JSON2" | json_field tags 0)" == "ui" ]] || fail "json input tag mismatch"
[[ -f "$TMP/repo/.tickets/$ID2.md" ]] || fail "upward discovery failed from sub/deep"

ID3="$(cd "$TMP/repo" && "$BIN" add --depends-on '' --type improvement --priority critical --title 'Speed up index' --by agent-1)"
pass "add (flags, stdin JSON, upward discovery, special chars)"

(
  cd "$TMP/repo"
  [[ "$("$BIN" show "$ID3" --json | json_field model)" == null ]] || fail "inferred model from actor"
  mkdir "$TMP/models"
  cd "$TMP/models"
  input='{"depends_on":[],"title":"Lost write","by":"codex","model":"astra-6.2"}'
  id="$(printf '%s' "$input" | "$BIN" add --json | json_field id)"
  "$BIN" update "$id" --add-tag durability,confirmed --by reviewer >/dev/null
  "$BIN" list --all --tag confirmed --json | python3 -c '
import json, sys
t, = json.load(sys.stdin)
assert (t["created_by"], t["model"]) == ("codex", "astra-6.2")
assert "durability" in t["tags"]'
  override="$(printf '%s' "$input" | "$BIN" add --model neon --json | json_field id)"
  grep -qx 'model: neon' ".tickets/$override.md" || fail "--model did not override JSON"
  printf -v long '%0128d' 0
  expect_error add --title overlong --depends-on '' --model "$long"
  expect_error add --from-json "{\"title\":\"overlong\",\"depends_on\":[],\"model\":\"$long\"}"
)
pass "reporting model is optional and survives independent review"

# 3. Show & body preservation with fake '## Log' inside body
SHOW1="$(cd "$TMP/repo" && "$BIN" show "$ID1" --json)"
[[ "$(printf '%s' "$SHOW1" | json_field title)" == 'Crash on "empty" input' ]] || fail "title mismatch"
BODY1="$(printf '%s' "$SHOW1" | json_field body)"
[[ "$BODY1" == *"Not a real log"* ]] || fail "body corrupted by ## Log inside body"
pass "show preserves multiline body and quotes in JSON"

# 4. List filtering and priority sorting (critical > high > low)
LIST_ALL="$(cd "$TMP/repo" && "$BIN" list --json)"
[[ "$(printf '%s' "$LIST_ALL" | json_field 0 id)" == "$ID3" ]] || fail "expected critical ticket first"
[[ "$(printf '%s' "$LIST_ALL" | json_field 1 id)" == "$ID1" ]] || fail "expected high ticket second"
[[ "$(printf '%s' "$LIST_ALL" | json_field 2 id)" == "$ID2" ]] || fail "expected low ticket third"

LIST_BUGS="$(cd "$TMP/repo" && "$BIN" list --type bug --json)"
BUG_COUNT="$(printf '%s' "$LIST_BUGS" | python3 -c 'import json,sys; print(len(json.load(sys.stdin)))')"
[[ "$BUG_COUNT" == "1" ]] || fail "expected 1 bug, got $BUG_COUNT"
ROWS="$(cd "$TMP/repo" && "$BIN" list --type bug)"
[[ "$ROWS" == "$ID1 "* && "$ROWS" != *$'\n'* ]] || fail "piped list must contain only ticket rows"
pass "list sorts by priority and filters by type"
overview_matches "$TMP/repo"

# 5. Claim --next, heartbeat, double-claim rejection
CLAIMED="$(cd "$TMP/repo" && "$BIN" claim --next --by worker-a --ttl 30m --json)"
CID="$(printf '%s' "$CLAIMED" | json_field id)"
CTOK="$(printf '%s' "$CLAIMED" | json_field claim_token)"
[[ "$CID" == "$ID3" ]] || fail "claim --next did not pick highest priority ($CID vs $ID3)"
[[ -n "$CTOK" && "$CTOK" != "null" ]] || fail "missing claim_token"
grep -F "| [$CID](.tickets/$CID.md) | in_progress |" "$TMP/repo/TICKETS.md" |
  grep -qF "worker-a until " || fail "claim missing from overview"
CLAIM_ROW="$(grep -F "| [$CID]" "$TMP/repo/TICKETS.md")"

if (cd "$TMP/repo" && "$BIN" claim "$ID3" --by worker-b --json >/dev/null 2>&1); then
  fail "second claim on active ticket should have failed"
fi

HB="$(cd "$TMP/repo" && "$BIN" heartbeat "$ID3" --by worker-a --token "$CTOK" --ttl 1h --json)"
REM="$(printf '%s' "$HB" | json_field lease_remaining_sec)"
(( REM > 3500 )) || fail "heartbeat did not extend TTL (remaining=$REM)"
[[ "$(grep -F "| [$CID]" "$TMP/repo/TICKETS.md")" != "$CLAIM_ROW" ]] || fail "overview lease was not renewed"
pass "claim --next, double-claim rejection, heartbeat"

# 6. TTL expiration (lazy read-only detection + auto-reclaim + zombie protection)
CLAIMED_SHORT="$(cd "$TMP/repo" && "$BIN" claim "$ID1" --by slow-agent --ttl 1s --json)"
OLD_TOK="$(printf '%s' "$CLAIMED_SHORT" | json_field claim_token)"
cp "$TMP/repo/.tickets/$ID1.md" "$TMP/before-expiry.md"
cp "$TMP/repo/TICKETS.md" "$TMP/before-expiry-overview.md"

sleep 2

# Read-only show & list must report available=true, lease_expired=true WITHOUT modifying the file!
SHOW_EXP="$(cd "$TMP/repo" && "$BIN" show "$ID1" --json)"
[[ "$(printf '%s' "$SHOW_EXP" | json_field status)" == "open" ]] || fail "expired ticket effective status not open"
[[ "$(printf '%s' "$SHOW_EXP" | json_field stored_status)" == "in_progress" ]] || fail "stored_status changed on read"
[[ "$(printf '%s' "$SHOW_EXP" | json_field lease_expired)" == "true" ]] || fail "lease_expired should be true"
[[ "$(printf '%s' "$SHOW_EXP" | json_field expired_reason)" == "lease_expired" ]] || fail "wrong expired_reason"
cmp -s "$TMP/before-expiry.md" "$TMP/repo/.tickets/$ID1.md" || fail "show mutated file on disk!"

(cd "$TMP/repo"
  expect_error heartbeat "$ID1" --by slow-agent --token "$OLD_TOK"
  expect_error done "$ID1" --by slow-agent --token "$OLD_TOK"
)
cmp -s "$TMP/before-expiry-overview.md" "$TMP/repo/TICKETS.md" || fail "read-only command changed overview"
cmp -s "$TMP/before-expiry.md" "$TMP/repo/.tickets/$ID1.md" || fail "expired token mutated ticket"

# Reusing an actor name must not let an old process work without the new token.
RECLAIMED="$(cd "$TMP/repo" && "$BIN" claim --next --type bug --by slow-agent --ttl 30m --json)"
[[ "$(printf '%s' "$RECLAIMED" | json_field id)" == "$ID1" ]] || fail "claim --next did not reclaim expired bug"
NEW_TOK="$(printf '%s' "$RECLAIMED" | json_field claim_token)"
[[ "$NEW_TOK" != "$OLD_TOK" ]] || fail "claim token was not rotated on reclaim"

(cd "$TMP/repo"
  expect_error done "$ID1" --by slow-agent --token "$OLD_TOK"
  expect_error heartbeat "$ID1" --by slow-agent --token "$OLD_TOK"
  expect_error done "$ID1" --by slow-agent
  expect_error heartbeat "$ID1" --by slow-agent
  expect_error release "$ID1"
  expect_error cancel "$ID1"
  expect_error reopen "$ID1" --force
)

DONE1="$(cd "$TMP/repo" && "$BIN" done "$ID1" --by slow-agent --token "$NEW_TOK" --json)"
[[ "$(printf '%s' "$DONE1" | json_field status)" == "done" ]] || fail "done failed for valid owner"
overview_matches "$TMP/repo"
pass "TTL expiration (lazy read-only), auto-reclaim, zombie rejection, done"

# 7. Dead local PID instant detection + reap
(exit 0) &
DEAD_PID=$!
wait "$DEAD_PID"

(cd "$TMP/repo" && "$BIN" claim "$ID2" --by crashed-agent --ttl 1h --pid "$DEAD_PID" --json >/dev/null)
SHOW_PID="$(cd "$TMP/repo" && "$BIN" show "$ID2" --json)"
[[ "$(printf '%s' "$SHOW_PID" | json_field lease_expired)" == "true" ]] || fail "dead PID not detected"
[[ "$(printf '%s' "$SHOW_PID" | json_field expired_reason)" == "pid_dead" ]] || fail "expected pid_dead reason"

cp "$TMP/repo/TICKETS.md" "$TMP/before-reap.md"
REAP_DRY="$(cd "$TMP/repo" && "$BIN" reap --dry-run --json)"
[[ "$(printf '%s' "$REAP_DRY" | json_field reaped)" == "1" ]] || fail "reap --dry-run count wrong"
cmp -s "$TMP/before-reap.md" "$TMP/repo/TICKETS.md" || fail "dry-run reap changed overview"
REAP_REAL="$(cd "$TMP/repo" && "$BIN" reap --json)"
[[ "$(printf '%s' "$REAP_REAL" | json_field reaped)" == "1" ]] || fail "reap count wrong"
SHOW_REAPED="$(cd "$TMP/repo" && "$BIN" show "$ID2" --json)"
[[ "$(printf '%s' "$SHOW_REAPED" | json_field stored_status)" == "open" ]] || fail "reap did not reset stored_status to open"
grep -F "| [$ID2](.tickets/$ID2.md) | open |" "$TMP/repo/TICKETS.md" |
  grep -q ' |  |$' || fail "reaped claim remains in overview"
pass "dead local PID instant detection + reap"

# Release, cancel, reopen, update, comment, stats
(cd "$TMP/repo" && "$BIN" release "$ID3" --by worker-a --token "$CTOK" --note "need more info" --json >/dev/null)
[[ "$(cd "$TMP/repo" && "$BIN" show "$ID3" --json | json_field status)" == "open" ]] || fail "release failed"
overview_matches "$TMP/repo"
(cd "$TMP/repo"
  expect_error release "$ID1"
  expect_error reopen "$ID3"
)
(cd "$TMP/repo" && "$BIN" update "$ID3" --priority medium --add-tag perf \
  --title 'Fix [link](https://example.test) \| <b>&copy;</b> `code` **bold**' --json >/dev/null)
overview_matches "$TMP/repo"
(cd "$TMP/repo" && "$BIN" comment "$ID3" "Profiled hot loop" --by worker-a --json >/dev/null)
(cd "$TMP/repo" && "$BIN" cancel "$ID3" --note "duplicate" --json >/dev/null)
[[ "$(cd "$TMP/repo" && "$BIN" show "$ID3" --json | json_field status)" == "cancelled" ]] || fail "cancel failed"
overview_matches "$TMP/repo"
(cd "$TMP/repo" && "$BIN" reopen "$ID3" --note "actually needed" --json >/dev/null)
[[ "$(cd "$TMP/repo" && "$BIN" show "$ID3" --json | json_field status)" == "open" ]] || fail "reopen failed"
overview_matches "$TMP/repo"

STATS="$(cd "$TMP/repo" && "$BIN" stats --json)"
[[ "$(printf '%s' "$STATS" | json_field total)" == "3" ]] || fail "stats total mismatch"
[[ "$(printf '%s' "$STATS" | json_field done)" == "1" ]] || fail "stats done mismatch"
[[ "$(printf '%s' "$STATS" | json_field open)" == "2" ]] || fail "stats open mismatch"
pass "release, update, comment, cancel, reopen, stats"

# Existing projects can backfill the index, and deletions disappear on refresh.
(
  cd "$TMP/repo"
  mv TICKETS.md "$TMP/previous-overview.md"
  "$BIN" comment "$ID3" "regenerate missing overview" >/dev/null
  cmp -s TICKETS.md "$TMP/previous-overview.md" || fail "comment did not restore the overview"
)
mkdir "$TMP/overview"
(
  cd "$TMP/overview"
  printf 'Handwritten project file\n' >TICKETS.md
  REMOVED="$("$BIN" add --depends-on '' --title "Will be removed" 2>"$TMP/overview-warning")"
  grep -qF 'could not refresh TICKETS.md' "$TMP/overview-warning" || fail "missing overview warning"
  grep -qx 'Handwritten project file' TICKETS.md || fail "overwrote a handwritten file"
  mv TICKETS.md "$TMP/handwritten.md"
  "$BIN" init >/dev/null
  grep -qF "| [$REMOVED](.tickets/$REMOVED.md)" TICKETS.md || fail "init did not backfill the overview"
  rm ".tickets/$REMOVED.md"
  "$BIN" reap >/dev/null
  ! grep -qF "$REMOVED" TICKETS.md || fail "removed ticket remains in overview"
)
pass "overview tracks ticket changes and protects handwritten Markdown"

# Outside Git, neither a parent store nor an empty .git directory overrides init.
mkdir -p "$TMP/repo/standalone/.git" "$TMP/repo/standalone/src"
(cd "$TMP/repo/standalone/src" && "$BIN" init >/dev/null)
[[ -f "$TMP/repo/standalone/src/.tickets/.gitignore" ]] || fail "init reused an ancestor store outside Git"

# A nested checkout must neither read nor write its parent's tickets.
INNER="$TMP/repo/nested"
mkdir -p "$INNER/src"
git init -q --template= --separate-git-dir "$TMP/nested-git" "$INNER"
(
  cd "$INNER/src"
  [[ "$("$BIN" list --json)" == '[]' ]] || fail "nested checkout read parent tickets"
  INNER_ID="$("$BIN" add --depends-on '' --title "Nested project")"
  grep -qF "| [$INNER_ID](.tickets/$INNER_ID.md)" "$INNER/TICKETS.md" ||
    fail "first add did not publish an overview at the Git root"
  [[ -f "$INNER/.tickets/$INNER_ID.md" ]] || fail "first add missed nearest Git root"
  INIT="$(AGENTICKET_DIR="$TMP/custom" "$BIN" init --json)"
  [[ "$(printf '%s' "$INIT" | json_field dir)" == "$TMP/custom" ]] ||
    fail "init ignored AGENTICKET_DIR"
  [[ -f "$TMP/custom/.gitignore" ]] || fail "init did not create the configured store"
  CUSTOM_ID="$(AGENTICKET_DIR="$TMP/custom" "$BIN" add --depends-on '' --title "Custom store ticket")"
  grep -qF "| [$CUSTOM_ID](./$CUSTOM_ID.md)" "$TMP/custom/TICKETS.md" ||
    fail "custom store overview link is wrong"
  [[ ! -e "$INNER/src/.tickets" ]] || fail "init created a stray store"
)
git init -q --template= "$TMP/repo"
(cd "$TMP/repo/sub/deep" && "$BIN" init --json) |
  python3 -c 'import json, sys; assert json.load(sys.stdin)["dir"] == sys.argv[1]' "$TMP/repo/.tickets"
expect_error --dir "$(printf '%04096d' 0)" list
pass "discovery isolates nested Git projects and init respects the configured store"

(
  main="$TMP/worktree project"
  git init -q --template= "$main"
  cd "$main"
  id="$("$BIN" add --depends-on '' --title 'Shared work')"
  git add .tickets TICKETS.md
  git -c user.name=test -c user.email=test@example.invalid commit -qm seed
  git worktree add -q --detach "$TMP/worker A"
  git worktree add -q --detach "$TMP/worker B"
  cd "$TMP/worker A"
  token="$("$BIN" claim --next --by worker-a --json | json_field claim_token)"
  mkdir "$TMP/worker B/src"
  cd "$TMP/worker B/src"
  [[ "$("$BIN" list --available --json)" == '[]' ]] || fail "worktree offered a claimed ticket"
  expect_error claim "$id" --by worker-b
  cd "$TMP/worker A"
  "$BIN" done "$id" --by worker-a --token "$token" >/dev/null
  cd "$TMP/worker B/src"
  [[ "$("$BIN" show "$id" --json | json_field status)" == done ]] || fail "worktree missed completion"
  [[ "$("$BIN" init --json | json_field dir)" == "$main/.tickets" ]] || fail "worktree initialized its own store"
  next="$("$BIN" add --depends-on '' --title 'From worktree' --body "$TMP/worker B/src/file.c")"
  cd "$main"
  [[ "$("$BIN" show "$next" --json | json_field body)" == src/file.c ]] || fail "worktree add missed shared store or leaked its path"
)
pass "linked worktrees share live claims and completion despite stale tracked copies"

# A missing or misnamed file must not crash or redirect a write to another ticket.
(
  cd "$TMP/repo"
  expect_error show tk-missing
  expect_error comment tk-missing "not saved"
  cp ".tickets/$ID3.md" .tickets/tk-copy.md
  mkdir .tickets/tk-directory.md
  expect_error comment tk-copy "not saved"
  cmp -s ".tickets/$ID3.md" .tickets/tk-copy.md || fail "misnamed file changed the original"
  [[ "$("$BIN" stats --json | json_field total)" == 3 ]] || fail "invalid entries affected stats"
)
pass "missing and misnamed ticket files are rejected safely"

# The serialized tag line must round-trip all 32 tags at their maximum length.
(
  cd "$TMP/repo"
  TAGS=""
  for ((i = 0; i < 32; i++)); do
    printf -v TAG '%02d%061d' "$i" 0
    TAGS+="${TAGS:+,}$TAG"
  done
  TAGGED="$("$BIN" add --depends-on '' --title "Many tags" --tag "$TAGS")"
  "$BIN" comment "$TAGGED" "Rewrite the ticket" >/dev/null
  "$BIN" show "$TAGGED" --json |
    python3 -c 'import json, sys; assert json.load(sys.stdin)["tags"] == sys.argv[1].split(",")' "$TAGS"
)
pass "maximum tag list survives reading and rewriting"

# Nothing machine-local (absolute paths, user name, host name) reaches a ticket file.
HOMEDIR="$TMP/home"
PROJ="$HOMEDIR/proj"
PSTORE="$PROJ/.tickets"
mkdir -p "$PROJ"
git init -q --template= "$PROJ"
priv() {
  (cd "$PROJ" && HOME="$HOMEDIR" USER=alice-test LOGNAME=alice-test "$BIN" "$@")
}
pbody() { priv show "$1" --json | json_field body; }
ptitle() { priv show "$1" --json | json_field title; }

ANON="$(priv add --depends-on '' --title "Anonymous actor")"
grep -qx "created_by: agent" "$PSTORE/$ANON.md" || fail "default actor is not 'agent'"
! grep -rqF alice-test "$PSTORE" || fail "user name leaked into the store"
pass "default actor is anonymous"

check_rewrite() {
  local id out
  id="$(priv add --depends-on '' --title "rewrite case" --body "$1")"
  out="$(pbody "$id")"
  [[ "$out" == "$2" ]] || fail "rewrite: '$1' gave '$out', expected '$2'"
  rm "$PSTORE/$id.md"
}
check_rewrite "$PROJ/src/foo.c:42" "src/foo.c:42"
check_rewrite "cd $PROJ && make" "cd . && make"
check_rewrite "($PROJ/README.md)" "(README.md)"
check_rewrite "$PROJ/ " "./ "
check_rewrite "in $PROJ." "in ./."
check_rewrite "PATH=$PROJ/bin:$HOMEDIR/bin" "PATH=bin:~/bin"
check_rewrite "$HOMEDIR/proj-old/x" "~/proj-old/x"
check_rewrite "/x$PROJ/y" "/x$PROJ/y"
check_rewrite "$HOMEDIR/.config/a.toml" "~/.config/a.toml"
check_rewrite "$HOMEDIR" "~"
check_rewrite "$PROJ//src" "src"
check_rewrite "“$PROJ/a.c”" "“a.c”"
check_rewrite $'line one\n  see '"$PROJ/x.c"$'\nline three' $'line one\n  see x.c\nline three'
check_rewrite "no paths here: /usr/bin/env a/b ./c ~/d" "no paths here: /usr/bin/env a/b ./c ~/d"
TID="$(priv add --depends-on '' --title "Fix $PROJ/src/foo.c in $PROJ.")"
[[ "$(ptitle "$TID")" == "Fix src/foo.c in ./." ]] || fail "title not rewritten: $(ptitle "$TID")"
pass "local absolute paths are rewritten relative to the project and ~"

P="$PROJ/src/main.c"
H="$HOMEDIR/notes.txt"
EID="$(priv add --depends-on '' --title "Title $P" --body "Body $H" --tag paths)"
[[ "$(ptitle "$EID")" == "Title src/main.c" ]] || fail "add --title not rewritten"
[[ "$(pbody "$EID")" == "Body ~/notes.txt" ]] || fail "add --body not rewritten"
SID="$(printf 'stdin %s\n' "$P" | priv add --depends-on '' --title "stdin body" --body -)"
[[ "$(pbody "$SID")" == "stdin src/main.c" ]] || fail "add --body - not rewritten"
JID="$(printf '{"depends_on":[],"title":"json %s","body":"json body %s"}' "$P" "$H" | priv add --json | json_field id)"
[[ "$(ptitle "$JID")" == "json src/main.c" ]] || fail "JSON title not rewritten"
[[ "$(pbody "$JID")" == "json body ~/notes.txt" ]] || fail "JSON body not rewritten"
DID="$(priv add --from-json "{\"depends_on\":[],\"title\":\"desc\",\"description\":\"desc $P\"}")"
[[ "$(pbody "$DID")" == "desc src/main.c" ]] || fail "JSON description not rewritten"
priv update "$SID" --title "upd $H" --body "upd body $P" >/dev/null
[[ "$(ptitle "$SID")" == "upd ~/notes.txt" ]] || fail "update --title not rewritten"
[[ "$(pbody "$SID")" == "upd body src/main.c" ]] || fail "update --body not rewritten"
priv comment "$EID" "see $P" >/dev/null
TOK="$(priv claim "$EID" --json | json_field claim_token)"
priv release "$EID" --token "$TOK" --note "released $P" >/dev/null
TOK="$(priv claim "$EID" --json | json_field claim_token)"
priv done "$EID" --token "$TOK" --note "done $H" >/dev/null
priv reopen "$EID" --note "reopen $P" >/dev/null
priv cancel "$EID" --note "cancel $H" >/dev/null
for expected in "note: see src/main.c" "release: released src/main.c" "done: done ~/notes.txt" \
                "reopen: reopen src/main.c" "cancel: cancel ~/notes.txt"; do
  grep -qF "] $expected" "$PSTORE/$EID.md" || fail "log entry not rewritten: $expected"
done
! grep -rF "$TMP" "$PSTORE" || fail "absolute path leaked into the store"
pass "paths are rewritten through every free-text entry point"

mkdir -p "$TMP/reldir/work" "$TMP/reldir/flat"
RID="$(cd "$TMP/reldir" && "$BIN" --dir work/.tickets/ add --depends-on '' --title "rel" --body "see $TMP/reldir/work/a.c")"
[[ "$(cd "$TMP/reldir" && "$BIN" --dir work/.tickets show "$RID" --json | json_field body)" == "see a.c" ]] ||
  fail "relative --dir did not use its parent as the project root"
FID="$(cd "$TMP/reldir/flat" && "$BIN" --dir .tickets add --depends-on '' --title "flat" --body "in $TMP/reldir/flat.")"
grep -qF "| [$RID](.tickets/$RID.md)" "$TMP/reldir/work/TICKETS.md" ||
  fail "relative --dir did not publish the overview beside .tickets"
[[ "$(cd "$TMP/reldir/flat" && "$BIN" --dir .tickets show "$FID" --json | json_field body)" == "in ./." ]] ||
  fail "--dir without a slash did not use the current directory as the project root"
ln -s "$HOMEDIR" "$TMP/homelink"
LID="$(cd "$PROJ" && HOME="$TMP/homelink/" "$BIN" add --depends-on '' --title "link" --body "$TMP/homelink/a and $HOMEDIR/b")"
[[ "$(pbody "$LID")" == "~/a and ~/b" ]] || fail "symlinked HOME not rewritten: $(pbody "$LID")"
pass "relative --dir and symlinked HOME are handled"

(exit 0) &
DEAD_PID2=$!
wait "$DEAD_PID2"
priv claim "$ANON" --pid "$DEAD_PID2" --json >/dev/null
grep -qE '^claimed_host: host-[0-9a-f]{12}$' "$PSTORE/$ANON.md" || fail "claimed_host is not a fingerprint"
! grep -qxF "claimed_host: $(uname -n)" "$PSTORE/$ANON.md" || fail "raw hostname stored"
[[ "$(priv show "$ANON" --json | json_field expired_reason)" == "pid_dead" ]] ||
  fail "dead PID not detected with host fingerprint"
pass "claimed_host stores a host fingerprint and dead PIDs are still detected"

mkdir "$TMP/deps"
(
  cd "$TMP/deps"
  for args in flags json; do
    if [[ $args == flags ]]; then create=(--title omitted); else create=(--from-json '{"title":"omitted"}'); fi
    if err=$("$BIN" add "${create[@]}" --json 2>&1); then fail "accepted omitted dependencies"; fi
    [[ $(json_field error <<<"$err") == *"Missing dependencies"*"--depends-on"* ]] || fail "$err"
  done
  [[ ! -e .tickets ]] || fail "invalid creation initialized the store"
  expect_error add --from-json '{"title":"invalid","depends_on":null}'
  cli=$("$BIN" add --title CLI --depends-on '' --priority high)
  store=$("$BIN" add --title Store --depends-on '')
  child=$(printf '{"title":"Publish","priority":"critical","depends_on":["%s","%s"]}' "$cli" "$store" |
    "$BIN" add --json | json_field id)
  # A pre-feature ticket must remain claimable.
  grep -v '^depends_on:' ".tickets/$cli.md" >"$TMP/legacy.md"
  mv "$TMP/legacy.md" ".tickets/$cli.md"
  claim=$("$BIN" claim --next --json)
  [[ $(json_field id <<<"$claim") == "$cli" ]] || fail "next offered a blocked critical ticket"
  token=$(json_field claim_token <<<"$claim")
  [[ $("$BIN" deps "$child") == "$cli  in_progress"$'\n'"$store  open" ]] || fail "wrong dependency states"
  [[ $("$BIN" list --available --json | json_field 0 id) == "$store" ]] || fail "list offered blocked work"
  cp ".tickets/$child.md" "$TMP/before-claim"
  for args in direct forced next; do
    case $args in direct) pick=("$child");; forced) pick=("$child" --force);; next) pick=(--next --priority critical);; esac
    if err=$("$BIN" claim "${pick[@]}" --json 2>&1); then fail "claimed blocked work"; fi
    [[ $(json_field error <<<"$err") == *"$cli (in_progress)"*"$store (open)"* ]] || fail "$err"
  done
  cmp ".tickets/$child.md" "$TMP/before-claim" || fail "blocked claim changed the ticket"
  leaf=$("$BIN" add --title Leaf --depends-on "$child")
  expect_error update "$store" --depends-on "$leaf"
  expect_error update "$store" --depends-on "$store"
  expect_error add --title Typo --depends-on tk-absent
  "$BIN" done "$cli" --token "$token" >/dev/null
  "$BIN" cancel "$store" >/dev/null
  [[ $("$BIN" deps "$child" --json | json_field 1 status) == cancelled ]] || fail "lost cancelled dependency"
  expect_error claim "$child"
  "$BIN" reopen "$store" >/dev/null
  "$BIN" done "$store" >/dev/null
  [[ $("$BIN" show "$child" --json | json_field available) == true ]] || fail "all done did not unblock"
  [[ $("$BIN" claim --next --json | json_field id) == "$child" ]] || fail "next did not take newly ready ticket"
  "$BIN" reopen "$cli" >/dev/null
  expect_error claim "$child" --force
  "$BIN" update "$leaf" --depends-on "$store,$child" >/dev/null
  expect_error claim "$leaf"
  mv ".tickets/$cli.md" "$TMP/removed.md"
  [[ $("$BIN" deps "$child" --json | json_field 0 status) == missing ]] || fail "missing dependency hidden"
  expect_error claim "$child" --force
  "$BIN" update "$leaf" --depends-on '' >/dev/null
  [[ $("$BIN" claim "$leaf" --json | json_field id) == "$leaf" ]] || fail "clearing dependencies did not unblock"
)
pass "explicit prerequisites govern creation, inspection and atomic claims"

(
  src=$(cd "$(dirname "$0")/.." && pwd)
  read -ra cc <<<"${CC:-cc}"
  "${cc[@]}" -std=c99 -Dfsync=test_fsync "$src/agenticket.c" "$src/tests/fault_fsync.c" -o "$TMP/fault"
  mkdir "$TMP/durability"
  cd "$TMP/durability"
  id=$("$BIN" add --depends-on '' --title Original)
  cp ".tickets/$id.md" "$TMP/before-sync"
  if TEST_FSYNC=file "$TMP/fault" update "$id" --title Replaced; then fail "ignored file fsync EINVAL"; fi
  cmp "$TMP/before-sync" ".tickets/$id.md" || fail "published despite failed file sync"
  if compgen -G '.tickets/*.tmp.*' >/dev/null; then fail "left a temporary file"; fi
  rc=0
  claim=$(TEST_FSYNC=store "$TMP/fault" claim "$id" --json 2>warning) || rc=$?
  [[ $rc == 3 ]] || fail "directory sync failure returned $rc"
  grep -F "$id.md is visible, but crash durability is unconfirmed" warning >/dev/null || fail "missing durability warning"
  token=$(json_field claim_token <<<"$claim")
  "$BIN" done "$id" --token "$token" >/dev/null || fail "published claim token unusable"
)
pass "file sync failure preserves the ticket; directory sync failure preserves the claim and warns"

# Concurrency stress test: 40 parallel agents claiming 25 tickets
STRESS="$TMP/stress"
mkdir -p "$STRESS"
"$BIN" init --dir "$STRESS/.tickets" >/dev/null
for i in $(seq 1 25); do
  "$BIN" --dir "$STRESS/.tickets" add --depends-on '' --type task --title "Job $i" >/dev/null
done

RESULTS="$TMP/stress_results"
mkdir -p "$RESULTS"
PIDS=()
for w in $(seq 1 40); do
  (
    set +e
    out="$("$BIN" --dir "$STRESS/.tickets" claim --next --by "worker-$w" --ttl 10m --json 2>/dev/null)"
    rc=$?
    if [[ $rc -eq 0 ]]; then
      printf '%s' "$out" | json_field id > "$RESULTS/$w.id"
    elif [[ $rc -eq 2 ]]; then
      echo "EMPTY" > "$RESULTS/$w.empty"
    else
      echo "ERR:$rc" > "$RESULTS/$w.err"
    fi
  ) &
  PIDS+=($!)
done
for p in "${PIDS[@]}"; do wait "$p"; done

ERR_FILES=( "$RESULTS"/*.err )
if [[ -e "${ERR_FILES[0]}" ]]; then
  fail "concurrency errors occurred: $(cat "${ERR_FILES[@]}")"
fi

CLAIMED_COUNT="$(ls "$RESULTS"/*.id 2>/dev/null | wc -l)"
UNIQUE_COUNT="$(cat "$RESULTS"/*.id 2>/dev/null | sort -u | wc -l)"
EMPTY_COUNT="$(ls "$RESULTS"/*.empty 2>/dev/null | wc -l)"

[[ "$CLAIMED_COUNT" == "25" ]] || fail "expected 25 claims, got $CLAIMED_COUNT"
[[ "$UNIQUE_COUNT" == "25" ]] || fail "duplicate ticket claimed! unique=$UNIQUE_COUNT total=$CLAIMED_COUNT"
[[ "$EMPTY_COUNT" == "15" ]] || fail "expected 15 empty queue exits, got $EMPTY_COUNT"
overview_matches "$STRESS"
pass "concurrency stress test (40 parallel agents, 25 tickets, 0 collisions)"

echo "ALL $PASS TESTS PASSED!"
