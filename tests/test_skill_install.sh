#!/usr/bin/env bash
# Run from the repository root. Checks where install-skills.sh puts the
# Claude Code skill. Everything happens in a private HOME.
set -euo pipefail

src=$PWD
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export HOME="$tmp/home"
mkdir -p "$HOME"
unset CLAUDE_CONFIG_DIR OMARCHY_AGENT_CLAUDE_HOME DSH_HOME

# A profile helper that reports AGENTICKET_TEST_CLAUDE_PROFILE as the active
# Claude account, or fails when AGENTICKET_TEST_HELPER_FAILS is set.
helper_dir="$tmp/helper"
mkdir -p "$helper_dir"
cat > "$helper_dir/omarchy-agent-account-home" <<'EOF'
#!/bin/sh
test "$1" = claude || exit 1
test -z "${AGENTICKET_TEST_HELPER_FAILS:-}" || exit 1
printf '%s\n' "${AGENTICKET_TEST_CLAUDE_PROFILE:-}"
EOF

# A plain claude executable and one at the Omarchy account launcher path.
plain_dir="$tmp/plain/bin"
launcher_dir="$tmp/state/omarchy/agent-accounts/bin"
mkdir -p "$plain_dir" "$launcher_dir"
printf '#!/bin/sh\nexit 0\n' > "$plain_dir/claude"
printf '#!/bin/sh\nexit 0\n' > "$launcher_dir/claude"
chmod +x "$helper_dir/omarchy-agent-account-home" "$plain_dir/claude" "$launcher_dir/claude"
base_path=$PATH

# Run a copy of the installer from outside any Git repository, so its default
# mode does not depend on where this test runs: a linked worktree copies.
export GIT_CEILING_DIRECTORIES=$tmp
installer_dir="$tmp/plain src"
mkdir -p "$installer_dir"
cp -R "$src/install-skills.sh" "$src/skill" "$installer_dir/"

expect_claude_target() {
    local mode=$1 dest=$2 output
    shift 2
    output=$("$installer_dir/install-skills.sh" --dry-run "$@")
    if ! grep -Fxq "[dry-run] install Claude Code ($mode) -> $dest" <<< "$output"; then
        printf 'expected Claude Code target %s, got:\n%s\n' "$dest" "$output" >&2
        exit 1
    fi
}

profile="$tmp/active account"

# Elsewhere: a claude that is not the Omarchy launcher ignores the helper.
export PATH="$plain_dir:$helper_dir:$base_path"
AGENTICKET_TEST_CLAUDE_PROFILE=$profile expect_claude_target symlink "$HOME/.claude/skills/agenticket"

# Omarchy launcher with the primary account active: the helper prints nothing.
export PATH="$launcher_dir:$helper_dir:$base_path"
expect_claude_target symlink "$HOME/.claude/skills/agenticket"

# Omarchy launcher with another account active.
AGENTICKET_TEST_CLAUDE_PROFILE=$profile expect_claude_target symlink "$profile/skills/agenticket"

# An Omarchy launcher whose helper fails falls back to the default profile.
AGENTICKET_TEST_HELPER_FAILS=1 AGENTICKET_TEST_CLAUDE_PROFILE=$profile \
    expect_claude_target symlink "$HOME/.claude/skills/agenticket"

# An explicit CLAUDE_CONFIG_DIR wins over the launcher.
explicit="$tmp/explicit profile"
CLAUDE_CONFIG_DIR=$explicit AGENTICKET_TEST_CLAUDE_PROFILE=$profile \
    expect_claude_target copy "$explicit/skills/agenticket" --copy

# Dry runs create nothing.
test ! -e "$profile"
test ! -e "$explicit"
test ! -e "$HOME/.claude"

# A real copy into CLAUDE_CONFIG_DIR, then uninstall from it.
export PATH="$plain_dir:$base_path"
CLAUDE_CONFIG_DIR=$explicit "$installer_dir/install-skills.sh" --copy > /dev/null
cmp "$src/skill/agenticket/SKILL.md" "$explicit/skills/agenticket/SKILL.md"
test ! -e "$HOME/.claude/skills/agenticket"
CLAUDE_CONFIG_DIR=$explicit "$installer_dir/install-skills.sh" --uninstall > /dev/null
test ! -e "$explicit/skills/agenticket"

# From a linked worktree the default is a copy, because a symlink would break
# once the worktree is removed. --symlink still links; the main checkout links.
repo="$tmp/repo"
git -c init.defaultBranch=main init -q "$repo"
cp -R "$src/install-skills.sh" "$src/skill" "$repo/"
git -C "$repo" add -A
git -C "$repo" -c user.name=Test -c user.email=test@example.invalid commit -qm seed
git -C "$repo" worktree add -q --detach "$tmp/linked" HEAD
expect_mode() {
    local mode=$1 output
    shift
    output=$("$@" --dry-run)
    if ! grep -Fxq "[dry-run] install Claude Code ($mode) -> $HOME/.claude/skills/agenticket" <<< "$output"; then
        printf 'expected a %s install from %s, got:\n%s\n' "$mode" "$1" "$output" >&2
        exit 1
    fi
}
expect_mode copy "$tmp/linked/install-skills.sh"
expect_mode symlink "$tmp/linked/install-skills.sh" --symlink
expect_mode symlink "$repo/install-skills.sh"
"$tmp/linked/install-skills.sh" > /dev/null
test -d "$HOME/.claude/skills/agenticket" && test ! -L "$HOME/.claude/skills/agenticket"
cmp "$src/skill/agenticket/SKILL.md" "$HOME/.claude/skills/agenticket/SKILL.md"

echo 'Claude Code skill installer test passed'
