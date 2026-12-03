# Repository instructions

## Commit and push every change

After each completed change, run the relevant checks, commit the change, and push the commit to the current branch's configured upstream before reporting the work as done. This applies to documentation changes as well as code changes.

Review the diff and stage only the intended changes. Do not include unrelated work or force-push. If checks, the commit, or the push fail, report what failed and what remains uncommitted or unpushed.

## Refresh an existing installation after pushing

After a successful push of this repository, if `agenticket` is already on `PATH`, rebuild and install the binary and install the bundled skill before reporting completion:

```sh
if bin=$(command -v agenticket); then
    make -B install-all BINDIR="$(dirname "$bin")"
fi
```

Skip both installs if the binary is absent. If the refresh fails, report the installation error separately from the successful push.
