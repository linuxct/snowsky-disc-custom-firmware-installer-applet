#!/usr/bin/env bash
# Export only the pinned device libraries or OTA tools, never a working tree.
set -euo pipefail
rev=$1
shift
repo=../ota-automation
if ! git -C "$repo" cat-file -e "$rev^{commit}" 2>/dev/null; then
    repo=$(mktemp -d .build/archive.XXXXXXXX)
    trap 'rm -rf -- "$repo"' EXIT
    git init -q --bare "$repo"
    git -C "$repo" remote add origin https://github.com/linuxct/snowsky-disc-firmware-archive.git
    git -C "$repo" fetch -q --filter=blob:none --depth=1 origin "$rev"
fi
git -C "$repo" archive "$rev" -- "$@" | tar xf - -C .build
