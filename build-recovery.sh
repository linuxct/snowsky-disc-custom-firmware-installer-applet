#!/usr/bin/env bash
# Build the custom recovery squashfs (stock recovery rootfs + installer overlay).
set -euo pipefail
cd "$(dirname "$0")"

stock=${1:?usage: build-recovery.sh <stock-recovery-rootfs.squashfs> [out]}
out=${2:-recovery/recovery-rootfs.squashfs}

# Verify the stock rootfs is the decrypted stock recovery image (sha256 of the
# clean 16525725-byte squashfs extracted from the recovery partition backup).
echo "69cf17006c4faae28cf3897bbb5e572f54ada2f9e00f105da8d7a78d9992c2a9  $stock" | sha256sum -c -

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