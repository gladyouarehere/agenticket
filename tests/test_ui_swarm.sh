#!/bin/sh
# Interactive end-to-end test with real Claude Haiku workers.
set -eu

usage() {
    echo 'Usage: tests/test_ui_swarm.sh [--herdr | --herdr-desktop | --tmux]'
    echo 'Opens a live dashboard with two Claude Haiku workers and four sample tickets.'
    echo 'Uses your configured Claude account. The temporary repository and logs are kept.'
}

case "$#:${1:-}" in
    0:|1:--herdr) backend=herdr ;;
    1:--herdr-desktop) backend=herdr-desktop ;;
    1:--tmux) backend=tmux ;;
    1:--help|1:-h) usage; exit 0 ;;
    *) usage >&2; exit 2 ;;
esac
set -- "$backend"
if [ "$backend" = herdr-desktop ]; then set -- herdr-app hc; fi
for tool in git make claude "$@"; do
    command -v "$tool" >/dev/null || { echo "Missing executable: $tool" >&2; exit 1; }
done

src=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
make -C "$src" agenticket
cli=$src/agenticket
# The caller may already be working with a different Git checkout or ticket store.
for var in $(git rev-parse --local-env-vars); do unset "$var"; done
unset AGENTICKET_DIR
demo=$(mktemp -d "${TMPDIR:-/tmp}/agenticket-ui-XXXXXX")
mkdir "$demo/project"
cd "$demo/project"
git init -q -b demo/swarm
git config user.name 'Joe Schmoe'
git config user.email 'joe.schmoe@example.invalid'
git config commit.gpgSign false
cat > trails.csv <<'DATA'
name,km
Creek,4
Summit,9
Ridge,6
DATA
cat > AGENTS.md <<'RULES'
Commit each verified result on its ticket branch and merge that commit into
the local demo/swarm checkout before closing the ticket. Resolve concurrent
updates there so dependent tickets can read their prerequisites.
RULES
git add trails.csv AGENTS.md
git -c user.name='Joe Schmoe' -c user.email='joe.schmoe@example.invalid' commit -qm 'Add sample trail distances'

add() {
    "$cli" add --title "$1" --body "$2" --priority "$3" --depends-on "$4"
}
count=$(add 'Count the trails' 'Count the data rows in trails.csv. Write the integer and a newline to count.txt and verify it.' high '')
distance=$(add 'Total the trail distances' 'Sum the km column of trails.csv. Write the integer and a newline to distance.txt and verify it.' high '')
add 'Find the longest trail' 'Find the trail with the largest km value in trails.csv. Write its name and a newline to longest.txt and verify it.' medium '' >/dev/null
add 'Summarize the trail network' 'Read the integrated count.txt and distance.txt. Write one line to summary.txt in the format "<count> trails, <distance> km" using their actual values. Verify the line.' medium "$count,$distance" >/dev/null

printf 'Demo checkout: %s\n' "$PWD"
echo 'Two real Claude Haiku workers will process four tickets using your configured account.'
echo 'Workers should start their tickets without a permission prompt. Open a tab to type a follow-up.'
echo 'Watch the two running tickets, a ready ticket and a blocked summary.'
echo 'When all four finish, summary.txt should contain "3 trails, 19 km".'
echo 'In Supervisor, Ctrl-C stops dispatch and lets workers finish. Ctrl-K cancels workers and returns tickets.'
exec "$cli" swarm 2 "--$backend" --claude claude-haiku-5-5
