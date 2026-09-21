#!/bin/bash
# Build and test the Vulkan backend on a real Linux box, from this Mac, in
# one command.
#
#   bash scripts/linux-build.sh [host] [-- extra args for the remote command]
#
# The plugin has two backends (ADR 0028) and a Mac can only build one of
# them. This is the other half: rsync this worktree to a Linux machine with a
# Vulkan driver, run `scripts/build.sh` there, and stream the output back. It
# is the same shape as the engine's `scripts/linux-gate.sh`, for the same
# reason -- CI is retired, and "Linux keeps us honest on portability" needs
# something real behind it.
#
# Each worktree gets its own remote directory keyed by the worktree's folder
# name, so parallel sessions do not share a build directory. `.git` and
# `build` are not copied: the remote tree is build scratch, not a checkout.
set -uo pipefail
cd "$(dirname "$0")/.." || exit 1

HOST="${1:-the-brain}"
[ $# -gt 0 ] && shift
if [ "${1:-}" = "--" ]; then shift; fi
REMOTE_ARGS="$*"

NAME="$(basename "$PWD")"
REMOTE="lunalux-codec/$NAME"

command -v rsync >/dev/null 2>&1 || { echo "linux-build: rsync not on PATH" >&2; exit 1; }
ssh -o ConnectTimeout=5 -o BatchMode=yes "$HOST" true 2>/dev/null || {
    echo "linux-build: cannot ssh $HOST (needs a key and a ~/.ssh/config entry)" >&2
    exit 1
}

ssh -o BatchMode=yes "$HOST" "mkdir -p ~/$REMOTE" || exit 1

echo "==> syncing $NAME -> $HOST:$REMOTE"
rsync -a --delete \
    --exclude '.git' \
    --exclude 'build' \
    ./ "$HOST:$REMOTE/" || exit 1

echo "==> build + tests on $HOST ($REMOTE)"
# `bash -l` so a non-login SSH command still gets the user's PATH.
ssh -o BatchMode=yes "$HOST" \
    "bash -lc 'cd ~/$REMOTE && scripts/build.sh $REMOTE_ARGS'"
STATUS=$?

echo "==> $HOST exit: $STATUS"
exit $STATUS
