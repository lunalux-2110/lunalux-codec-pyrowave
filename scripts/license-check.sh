#!/bin/sh
# The licence audit, as a check that can fail.
#
#   scripts/license-check.sh
#
# This repository is MIT (ADR 0003, and CLAUDE.md's first hard rule) and it
# distributes derivatives of other people's code. Since C-10 it distributes
# considerably more of it -- the Vulkan backend links PyroWave's own
# implementation, Granite, volk and the Khronos headers -- so "the NOTICE is
# true" stopped being something a reader could hold in their head and became
# something worth asserting.
#
# What it asserts, in order:
#
#   1. Every vendored tree carries its own licence text, in the tree.
#   2. Every vendored tree is named in NOTICE.
#   3. No copyleft licence is present anywhere under vendor/. MIT is
#      GPLv2-compatible and Apache-2.0 is permissive; a GPL or LGPL tree
#      arriving in a re-vendor would change what this repo may be combined
#      with, and it should stop a build rather than be noticed later.
#
# It does not try to be a licence scanner. It checks the specific claims
# NOTICE makes, which is the thing that can silently stop being true.
set -eu

cd "$(dirname "$0")/.."

fail=0
say_fail() { echo "FAIL: $*" >&2; fail=1; }
say_ok()   { echo "  ok    $*"; }

echo "licence audit"

# --- 1 + 2: every vendored tree has a licence, and NOTICE names it --------
#
# tree path : the licence file inside it : the licence it must be
check_tree() {
    tree="$1"; licence="$2"; expect="$3"

    if [ ! -d "$tree" ]; then
        say_fail "$tree is missing"
        return
    fi
    if [ ! -f "$tree/$licence" ]; then
        say_fail "$tree has no $licence"
        return
    fi
    if ! grep -q "$tree" NOTICE; then
        say_fail "NOTICE does not name $tree"
        return
    fi
    say_ok "$tree -- $expect, licence text present, named in NOTICE"
}

check_tree vendor/pyrowave                                                  LICENSE    "MIT"
check_tree vendor/pyrowave/vulkan                                           LICENSE    "MIT"
check_tree vendor/pyrowave/vulkan/Granite                                   LICENSE    "MIT"
check_tree vendor/pyrowave/vulkan/Granite/third_party/volk                  LICENSE.md "MIT"
check_tree vendor/pyrowave/vulkan/Granite/third_party/khronos/vulkan-headers LICENSE.md "Apache-2.0 OR MIT"

# --- 3: nothing copyleft arrived -----------------------------------------
COPYLEFT="$(grep -rlE 'GNU General Public License|GNU Lesser General Public|Mozilla Public License|Common Development and Distribution' vendor 2>/dev/null || true)"
if [ -n "$COPYLEFT" ]; then
    say_fail "copyleft licence text found under vendor/:"
    echo "$COPYLEFT" >&2
else
    say_ok "no GPL, LGPL, MPL or CDDL text anywhere under vendor/"
fi

# --- what a built plugin actually pulls in -------------------------------
#
# Printed, not asserted: it is the thing a reader wants beside the list
# above, and it depends on which backend this machine built.
for candidate in build/lunalux-codec-pyrowave.dylib build/lunalux-codec-pyrowave.so; do
    [ -f "$candidate" ] || continue
    echo
    echo "$candidate links:"
    if [ "$(uname -s)" = "Darwin" ]; then
        otool -L "$candidate" | tail -n +2 | sed 's/^/  /'
    else
        ldd "$candidate" | sed 's/^/  /'
        echo "  and dlopens at run time:"
        strings "$candidate" | grep -E '^libvulkan\.so' | sort -u | sed 's/^/    /'
    fi
done

echo
if [ "$fail" -ne 0 ]; then
    echo "licence audit: FAIL" >&2
    exit 1
fi
echo "licence audit: PASS"
