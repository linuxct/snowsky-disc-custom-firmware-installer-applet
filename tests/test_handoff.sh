#!/usr/bin/env bash
set -euo pipefail
writer=$1 reader=$2 fixtures=$3
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
for scenario in root app changed plain; do
    work=$tmp/$scenario
    mkdir "$work"
    # The two simulators call their userdata mounts data and state.
    ln -s data "$work/state"
    "$writer" "$work" "$scenario" "$fixtures/sample.squashfs" "$fixtures/sample-recovery.squashfs"
    "$reader" "$work" "$scenario"
done
echo 'Applet to SDCR handoff tests passed'
