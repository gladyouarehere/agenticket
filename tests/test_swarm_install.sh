#!/bin/sh
# Run from the repository root. Restrict PATH to explicit build and test tools.
set -eu
src=$PWD
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/tools" "$tmp/project" "$tmp/bin" "$tmp/source"
cp agenticket.c Makefile "$tmp/source/"
cd "$tmp/source"
for tool in cc as ld git make install grep sed rm cat mkdir sh uname; do
    ln -s "$(command -v "$tool")" "$tmp/tools/$tool"
done
export PATH="$tmp/tools"
unset AGENTICKET_DIR
! command -v python
! command -v python3
make install BINDIR="$tmp/bin"
test -x "$tmp/bin/agenticket"
test ! -e "$tmp/bin/agenticket-swarm"
# An upgrade removes the retired runner shipped by the previous installer.
printf '%s\n' '"""Run ticket workers against a shared Git checkout and ticket store."""' > "$tmp/bin/agenticket-swarm"
make install BINDIR="$tmp/bin"
test ! -e "$tmp/bin/agenticket-swarm"
cli="$tmp/bin/agenticket"
cd "$tmp"
"$cli" swarm --help | grep -q 'MODEL'
cd project
git init -qb topic
git config user.name 'Joe Schmoe'
git config user.email 'joe.schmoe@example.invalid'
git commit -qm Initial --allow-empty
id=$("$cli" add --title 'Native installation test' --depends-on '')
"$cli" swarm 1 --plain --once --worker "$src/tests/swarm-fixture.sh"
"$cli" show "$id" --json | grep -q '"status":"done"'
branch=$(git for-each-ref --format='%(refname)' "refs/heads/swarm/*/$id")
test "$(git show "$branch:proof file")" = verified
test ! -e "proof file"
cd "$tmp/source"
make uninstall BINDIR="$tmp/bin"
test ! -e "$cli"
echo 'Interpreter-free installation test passed'
