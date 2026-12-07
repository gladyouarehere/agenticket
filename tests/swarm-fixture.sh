#!/bin/sh
# A non-interactive worker for offline swarm and installation tests.
set -eu
prompt=$1
id=$(printf '%s\n' "$prompt" | sed -n 's/^Ticket \(tk-[a-f0-9]*\) has already been claimed.*/\1/p')
test -n "$id"
if test -n "${SWARM_GATE:-}"; then
    count=0
    while ! test -f "$SWARM_GATE"; do
        count=$((count + 1))
        test "$count" -lt 200
        sleep 0.1
    done
fi
printf 'verified\n' > "proof file"
git add -- 'proof file'
git commit -qm "Verify installed worker"
"$AGENTICKET_CLI" done "$id" --token "$AGENTICKET_CLAIM_TOKEN" --note 'Verified using the installed CLI'
