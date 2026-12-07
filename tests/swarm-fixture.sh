#!/bin/sh
# A non-interactive worker for offline swarm and installation tests.
set -eu
prompt=$1
report=$(printf '%s\n' "$prompt" | sed -n 's/.*write \(\.agenticket-result-[a-f0-9]*\.json\) .*/\1/p')
test -n "$report"
if test -n "${SWARM_GATE:-}"; then
    count=0
    while ! test -f "$SWARM_GATE"; do
        count=$((count + 1))
        test "$count" -lt 200
        sleep 0.1
    done
fi
printf 'verified\n' > "proof file"
printf '%s\n' '{"summary":"Verified using the installed CLI","files":["proof file"]}' > "$report"
