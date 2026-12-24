#!/bin/bash
# Build and test the Vulkan backend on a real Linux box, from this Mac, in
# one command.
#
#   bash scripts/linux-build.sh [host] [-- extra args for the remote command]
#   bash scripts/linux-build.sh --install [host]   # and make it the installed plugin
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
#
# Where on the box (LX-08, the engine's `docs/linux-dev-box.md`): beside the
# engine's gate copies, as `~/lunalux/gate/codec-<worktree>`, touching the
# same `.gate-used` marker, so the engine's `linux-gate.sh` prunes these by
# the same rule (the newest three and anything used within a day are kept).
# `~/lunalux/codec-pyrowave` is the build the installed plugin came from,
# and it changes only with `--install`: after a green build, the tree is
# copied there (with its `build/`) and the `.so` into
# `~/.local/share/lunalux/codecs/`, where the engine's codec host looks off
# the Mac. Without it, nothing installed on the box moves.
set -uo pipefail
cd "$(dirname "$0")/.." || exit 1

INSTALL=""
if [ "${1:-}" = "--install" ]; then INSTALL=1; shift; fi
# The Linux box: first argument, else $LUNALUX_LINUX (the engine's
# scripts/fleet.env names it; export it, or pass the host).
HOST="${1:-${LUNALUX_LINUX:-}}"
[ -n "$HOST" ] || { echo "linux-build: pass the Linux host, or set LUNALUX_LINUX" >&2; exit 2; }
[ $# -gt 0 ] && shift
if [ "${1:-}" = "--" ]; then shift; fi
REMOTE_ARGS="$*"

NAME="$(basename "$PWD")"
REMOTE="lunalux/gate/codec-$NAME"

command -v rsync >/dev/null 2>&1 || { echo "linux-build: rsync not on PATH" >&2; exit 1; }
ssh -o ConnectTimeout=5 -o BatchMode=yes "$HOST" true 2>/dev/null || {
    echo "linux-build: cannot ssh $HOST (needs a key and a ~/.ssh/config entry)" >&2
    exit 1
}

# The marker is the prune's clock; an excluded file is safe from --delete.
ssh -o BatchMode=yes "$HOST" "mkdir -p ~/$REMOTE && touch ~/$REMOTE/.gate-used" || exit 1

echo "==> syncing $NAME -> $HOST:$REMOTE"
rsync -a --delete \
    --exclude '.git' \
    --exclude 'build' \
    --exclude '.gate-used' \
    ./ "$HOST:$REMOTE/" || exit 1

echo "==> build + tests on $HOST ($REMOTE)"
# `bash -l` so a non-login SSH command still gets the user's PATH.
ssh -o BatchMode=yes "$HOST" \
    "bash -lc 'cd ~/$REMOTE && scripts/build.sh $REMOTE_ARGS'"
STATUS=$?

if [ -n "$INSTALL" ] && [ "$STATUS" -eq 0 ]; then
    echo "==> installing on $HOST: ~/lunalux/codec-pyrowave, ~/.local/share/lunalux/codecs"
    ssh -o BatchMode=yes "$HOST" "
        mkdir -p ~/lunalux/codec-pyrowave ~/.local/share/lunalux/codecs &&
        rsync -a --delete --exclude .gate-used ~/$REMOTE/ ~/lunalux/codec-pyrowave/ &&
        cp ~/lunalux/codec-pyrowave/build/lunalux-codec-pyrowave.so ~/.local/share/lunalux/codecs/
    " || STATUS=$?
fi

echo "==> $HOST exit: $STATUS"
exit $STATUS
