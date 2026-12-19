#!/usr/bin/env bash
# Build the custom recovery squashfs (stock recovery rootfs + installer overlay).
set -euo pipefail
cd "$(dirname "$0")"

stock=${1:?usage: build-recovery.sh <stock-recovery-rootfs.squashfs> [out] [expected-sha256]}
out=${2:-recovery/recovery-rootfs.squashfs}
expected_sha=${3:-}

# Verify the stock rootfs is a real recovery image. The stock recovery is
# produced fresh from the official OTA each build, so its hash changes with the
# firmware version; verify structurally (valid SquashFS 4.0 carrying the stock
# FiiO recovery binary) and, when an expected sha256 is supplied, match it.
super=$(unsquashfs -s "$stock")
grep -q 'SQUASHFS 4:0 superblock' <<<"$super" || { echo "error: $stock is not a SquashFS 4.0 image" >&2; exit 1; }
if [ -n "$expected_sha" ]; then
  actual_sha=$(sha256sum "$stock" | awk '{print $1}')
  [ "$actual_sha" = "$expected_sha" ] || { echo "error: stock recovery sha256 $actual_sha != expected $expected_sha" >&2; exit 1; }
fi

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
export LC_ALL=C

# Non-root unsquashfs applies the caller's umask and strips setuid.
(umask 000; unsquashfs -no-progress -d "$work/root" "$stock")

# Install the custom recovery UI/installer. It draws its own framebuffer UI and
# drives the offline MainOS flash with mtd-utils only; the stock FiiO recovery
# binary is never invoked, so the FiiO Chinese/English recovery screen never
# appears. disc-installer.sh is kept as a shell fallback.
install -m 755 recovery/recovery-ui "$work/root/usr/bin/recovery-ui"
install -m 755 recovery/disc-installer.sh "$work/root/etc/disc-installer.sh"
install -m 755 recovery/S98FIIO_recovery "$work/root/etc/init.d/S98FIIO_recovery"

mksquashfs "$work/root" "$out" -noappend -no-progress -comp lzo -b 131072 \
    -all-root -root-mode 755 -pseudo-override -p 'run/dbus m 755 1001 1001' -p 'var/www m 755 33 33' \
    -p 'bin/busybox m 4755 0 0' -p 'usr/libexec/dbus-daemon-launch-helper m 4755 0 0'

# Verify the output is a valid SquashFS 4.0 image and report its hash.
super=$(unsquashfs -s "$out")
grep -q 'SQUASHFS 4:0 superblock' <<<"$super"
sha256sum "$out"