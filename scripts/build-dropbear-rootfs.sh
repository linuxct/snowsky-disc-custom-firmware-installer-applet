#!/usr/bin/env bash
# Build a custom MainOS rootfs with the Dropbear SSH server built in, from the
# decrypted stock 2.73 rootfs. This is the image you stage on the SD card as
# rootfs.squashfs and install through the custom recovery.
#
# Usage: bash scripts/build-dropbear-rootfs.sh <decrypted-stock-rootfs.squashfs> <out.squashfs>
#   <decrypted-stock-rootfs.squashfs> = stock 2.73 MainOS rootfs (SquashFS 4.0)
#   <out.squashfs>                    = output custom rootfs (plain, non-encrypted)
set -euo pipefail
cd "$(dirname "$0")/.."

stock=${1:?usage: $0 <decrypted-stock-rootfs.squashfs> <out.squashfs>}
out=${2:?usage: $0 <decrypted-stock-rootfs.squashfs> <out.squashfs>}

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
export LC_ALL=C

# Non-root unsquashfs applies the caller's umask and strips setuid.
(umask 000; unsquashfs -no-progress -d "$work/root" "$stock")

# Install the Dropbear autostart hook. It is inert until the owner runs the
# DiscSSH applet to drop in their key, so the image stays stock-equivalent.
install -m 755 assets/S97disc-ssh-stock.in "$work/root/etc/init.d/S97disc-ssh"

# Rebuild with the same compression/metadata recipe as the stock image.
mksquashfs "$work/root" "$out" -noappend -no-progress -comp lzo -b 131072 \
    -all-root -root-mode 755 -pseudo-override -p 'run/dbus m 755 1001 1001' -p 'var/www m 755 33 33' \
    -p 'bin/busybox m 4755 0 0' -p 'usr/libexec/dbus-daemon-launch-helper m 4755 0 0'

# Verify it is a valid SquashFS 4.0 image and report its hash.
super=$(unsquashfs -s "$out")
grep -q 'SQUASHFS 4:0 superblock' <<<"$super"
sha256sum "$out"
