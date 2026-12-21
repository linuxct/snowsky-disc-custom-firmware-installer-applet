#!/usr/bin/env bash
# Build the custom recovery squashfs (stock recovery rootfs + installer overlay).
set -euo pipefail
cd "$(dirname "$0")/.."

stock=${1:?usage: build-recovery.sh <stock-recovery-rootfs.squashfs> [out] [expected-sha256]}
out=${2:-recovery/recovery-rootfs.squashfs}
expected_sha=${3:-}

# The applet must be able to identify and restore this exact stock build.
stock_sha=$(awk '$2 == "STOCK_SHA" {gsub(/"/, "", $3); print $3}' src/session.h)
actual_sha=$(sha256sum "$stock" | awk '{print $1}')
if [[ "$actual_sha" != "$stock_sha" || ( -n "$expected_sha" && "$actual_sha" != "$expected_sha" ) ]]; then
  echo "error: expected stock recovery 18 ($stock_sha), got $actual_sha" >&2
  exit 1
fi

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
export LC_ALL=C

# Non-root unsquashfs applies the caller's umask and strips setuid.
(umask 000; unsquashfs -no-progress -d "$work/root" "$stock")

# Keep the original launcher outside rcS's S??* glob for unstaged boots.
mv "$work/root/etc/init.d/S98FIIO_recovery" "$work/root/etc/fiio-recovery-stock"
chmod 755 "$work/root/etc/fiio-recovery-stock"
install -m 755 recovery/recovery-ui "$work/root/usr/bin/recovery-ui"
install -m 755 recovery/S98FIIO_recovery "$work/root/etc/init.d/S98FIIO_recovery"

mksquashfs "$work/root" "$out" -noappend -no-progress -comp lzo -b 131072 \
    -all-root -root-mode 755 -pseudo-override -p 'run/dbus m 755 1001 1001' -p 'var/www m 755 33 33' \
    -p 'bin/busybox m 4755 0 0' -p 'usr/libexec/dbus-daemon-launch-helper m 4755 0 0'

# Verify the output is a valid SquashFS 4.0 image and report its hash.
super=$(unsquashfs -s "$out")
grep -q 'SQUASHFS 4:0 superblock' <<<"$super"
sha256sum "$out"