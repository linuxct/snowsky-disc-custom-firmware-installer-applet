#!/usr/bin/env bash
set -euo pipefail
zip=$1 build=$(realpath "$2") libs=$3 app=$4
out=$(dirname "$zip")
tmp=$(mktemp -d "$out/applet.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
mkdir -p "$tmp"/{root/{etc/product_version,lib,usr/lib,dev,sys,proc,tmp},dev,sys/class/gpio,work/sdcard}
unzip -q "$zip" -d "$tmp/work/sdcard"
# Model the original pair saved by a previous install, not files from the applet.
stamp=2026-12-22T09-54-00Z
mkdir -p "$tmp/work/backup"/{Recovery,RecoveryKernel}
cp "$5" "$tmp/work/backup/RecoveryKernel/$stamp.bin"
case "$6" in
    *.zip) unzip -p "$6" stock-recovery.squashfs > "$tmp/work/backup/Recovery/$stamp.mtd" ;;
    *) cp "$6" "$tmp/work/backup/Recovery/$stamp.mtd" ;;
esac
(cd "$tmp/work/backup/Recovery" && sha256sum "$stamp.mtd" > "$stamp.mtd.sha256.txt")
(cd "$tmp/work/backup/RecoveryKernel" && sha256sum "$stamp.bin" > "$stamp.bin.sha256.txt")
# Use the loader and libc from the exact image in the installer ZIP.
unsquashfs -no-progress -strict-errors -f -d "$tmp/root" \
    "$tmp/work/sdcard/$app/recovery-rootfs.squashfs" lib >/dev/null
cp "$build/sample.squashfs" "$tmp/work/sdcard/MainOS.squashfs"
cp "$build/sample.squashfs" "$tmp/work/sdcard/$app/MainOS.squashfs"
printf 'PRODUCT=SNOWSKY_DISC\nMAIN_OS_VER=273\nRECOVERY_OS_VER=18\nOS_TYPE=MAIN_OS\n' > "$tmp/root/etc/product_version/version.in"
touch "$tmp"/sys/class/gpio/{export,unexport}
for pin in 45 46 47; do
    gpio=$tmp/sys/class/gpio/gpio$pin
    mkdir "$gpio"
    touch "$gpio/direction"
    echo 1 > "$gpio/value"
    ln "$gpio/value" "$tmp/work/button$pin"
done
truncate -s 1555200 "$tmp/dev/fb0"
run=(timeout 30 bwrap --die-with-parent --unshare-all --clearenv --ro-bind "$tmp/root" /
     --proc /proc --ro-bind "$libs" /usr/lib
     --bind "$tmp/dev" /dev --bind "$tmp/sys" /sys --bind "$tmp/work" /tmp --chdir /tmp
     --ro-bind "$(command -v qemu-mipsel-static)" /tmp/qemu --ro-bind "$out/test_applet" /tmp/test_applet
     --ro-bind "$build/test_fb.so" /tmp/test_fb.so /tmp/qemu -cpu P5600)
"${run[@]}" "/tmp/sdcard/$app/$app" --preview > "$out/approval.ppm"
"${run[@]}" -E LD_PRELOAD=/tmp/test_fb.so /tmp/test_applet
# Compare the actual ZIP's preview with the interactive approval frame.
python3 - "$out" "$tmp/work" <<'PY'
from pathlib import Path
import sys
out, frames = map(Path, sys.argv[1:])
for src in frames.glob('*.bgra'):
    raw = src.read_bytes()
    assert len(raw) == 360 * 360 * 4
    pixels = bytearray(360 * 360 * 3)
    for i in range(3):
        pixels[i::3] = raw[2-i::4]
    data = b'P6\n360 360\n255\n' + pixels
    (out / (src.stem + '.ppm')).write_bytes(data)
assert (out / 'approval.ppm').read_bytes() == (out / 'firmware.ppm').read_bytes()
print('Packaged applet: full preview matches the interactive 360 x 360 frame')
PY
