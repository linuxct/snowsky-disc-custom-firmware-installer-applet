#!/bin/sh
#
# Custom SNOWSKY DISC recovery installer.
#
# This replaces FiiO's recovery launch hook (S98FIIO_recovery) inside our own
# recovery rootfs. When the SD card carries a plain, non-encrypted
# rootfs.squashfs it is flashed to the MainOS partition while the device is
# offline (we booted from the recovery slot, so MainOS is not running). The
# stock FiiO recovery binary is kept as the fallback for a card with no custom
# image, so the device still behaves like stock when nothing is staged.
#
# No FiiO signature mechanism is bypassed and no MainOS partition is touched
# while MainOS is live: the boot flag flips to the recovery slot from the
# MainOS-side app, and this script only runs once the device has rebooted into
# this recovery environment. It mirrors FiiO's own recovery->MainOS update
# flow (mtd helpers, flash_erase + nandwrite, boot-flag flip) but reads a
# plain SquashFS from the SD card instead of decrypted OTA chunks.

export PATH=/bin:/sbin:/usr/bin:/usr/sbin
CARD=/tmp/sdcard
IMG=$CARD/rootfs.squashfs
# The MainOS app writes the user's selected image here as a CARD-RELATIVE path
# before rebooting into recovery. We resolve it against our own $CARD mount,
# because the absolute path differs between MainOS and recovery.
SELECTION=$CARD/install-file-selection.txt
LOG=/tmp/disc-install.log
FAIL=/tmp/disc-install.failed
# The recovery slot is always rootfs2, so the MainOS rootfs target is always
# the "rootfs" partition (the other slot). Never write the slot we booted from.
TARGET=rootfs
# 128 MiB MainOS rootfs partition; a valid image must fit with a margin.
MAX_IMAGE=$((120 * 1024 * 1024))
VERIFY_SIZE=4194304

# Reuse FiiO's own mtd helpers rather than reimplementing them.
. /etc/ota_bin/ota_utils.sh

# Keep the hardware watchdog fed while we flash. The stock recovery binary
# feeds it; our installer owns it now so a slow erase/write cannot reset us.
if [ -x /usr/bin/cmd_watchdog ]; then
    /usr/bin/cmd_watchdog start 60000 >/dev/null 2>&1
    ( while [ -e /proc/$$/fd/99 ]; do /usr/bin/cmd_watchdog feed >/dev/null 2>&1; sleep 5; done ) >/dev/null 2>&1 &
fi

exec >> "$LOG" 2>&1
echo "=== disc-installer started $(date) ==="

log() { echo "$@"; }

fail() {
    log "FAILED: $1"
    touch "$FAIL"
    exit 1
}

# Locate and mount the SD card, the same discovery the stock recovery uses:
# look for a block device under /dev/sd* or /dev/mmcblk0p1 and mount it at
# /tmp/sdcard. The stock recovery binary does mkdir -p before mounting.
find_sdcard() {
    mkdir -p "$CARD"
    for d in /dev/mmcblk0p1 /dev/sda1; do
        [ -b "$d" ] || continue
        mount -o iocharset=utf8 "$d" "$CARD" 2>/dev/null && { echo "$d"; return 0; }
        mount "$d" "$CARD" 2>/dev/null && { echo "$d"; return 0; }
    done
    for d in /dev/sd*[0-9]; do
        [ -b "$d" ] || continue
        mount -o iocharset=utf8 "$d" "$CARD" 2>/dev/null && { echo "$d"; return 0; }
        mount "$d" "$CARD" 2>/dev/null && { echo "$d"; return 0; }
    done
    return 1
}

# Replicate FiiO's target-slot selection for the recovery->MainOS update. In
# recovery the boot flag is "ota:kernel2", so FiiO's own helper returns the
# "rootfs" partition (MainOS). We assert that explicitly instead of trusting
# the flag, so we can never erase the slot we are running from.
target_rootfs_dev() {
    str=$(mtd_read_str ota) || return 1
    case "$str" in
        *ota:kernel2*) name=$TARGET ;;   # recovery active -> write MainOS slot
        *)             name=$TARGET ;;   # still write the MainOS slot
    esac
    mtd_name_to_dev "$name"
}

# Flip the boot flag back to the MainOS kernel so the next boot lands on the
# freshly written system, exactly like FiiO's local_set_next_boot_device.
set_boot_mainos() {
    str=$(mtd_read_str ota) || return 1
    case "$str" in
        *ota:kernel2*) newname=kernel ;;  # was recovery -> boot MainOS
        *)             newname=kernel ;;
    esac
    mtd_write_str ota "ota:$newname"
}

log "scanning for SD card image"
if ! SDDEV=$(find_sdcard); then
    log "no SD card found; falling back to stock recovery"
    exec /usr/bin/recovery &
    exit 0
fi
log "SD card on $SDDEV"

# Resolve WHICH image the user selected in MainOS. The app wrote a
# card-relative path to install-file-selection.txt before rebooting; resolve
# it against our own $CARD mount. Without the file, fall back to the legacy
# rootfs.squashfs default so older applets still work.
if [ -f "$SELECTION" ]; then
    REL=$(head -n 1 "$SELECTION" | tr -d '\r\n ')
    case "$REL" in
        ''|/*|*..*) log "selection '$REL' rejected (must be card-relative)" ;;
        *) IMG="$CARD/$REL"; log "selection applied: flashing '$IMG' (rel '$REL')" ;;
    esac
else
    log "no selection file; using default $IMG"
fi

if [ ! -f "$IMG" ]; then
    log "no $IMG on card; falling back to stock recovery"
    exec /usr/bin/recovery &
    exit 0
fi

SIZE=$(ls -l -L "$IMG" | awk '{print $5}')
case "$SIZE" in ''|*[!0-9]*) fail "cannot read image size" ;; esac
[ "$SIZE" -gt 0 ] || fail "image is empty"
[ "$SIZE" -le "$MAX_IMAGE" ] || fail "image too large for MainOS partition"
log "image size $SIZE bytes"

# Verify the SquashFS 4 superblock before any erase happens: magic "hsqs" and
# version field 4. Refuse anything else so we never erase a partition with
# junk.
MAGIC=$(dd if="$IMG" bs=1 count=4 2>/dev/null)
[ "$MAGIC" = "hsqs" ] || fail "not a SquashFS image"
VER=$(dd if="$IMG" bs=1 skip=28 count=4 2>/dev/null | od -An -tu4 2>/dev/null | tr -d ' ')
[ "$VER" = "4" ] || fail "not SquashFS version 4"
log "SquashFS 4.0 header OK"

ROOTFS_DEV=$(target_rootfs_dev) || fail "rootfs target partition not found"
log "target partition $ROOTFS_DEV"

# Refuse to write if the image does not fit the partition (FiiO's own guard).
mtd_check_size "$ROOTFS_DEV" "$SIZE" 100 || fail "image does not fit target partition"

# Erase then write, mirroring FiiO's ota_update_rootfs_squashfs.sh flow.
log "erasing $ROOTFS_DEV"
flash_erase "$ROOTFS_DEV" 0 0 || fail "flash_erase failed"

log "writing image to $ROOTFS_DEV"
nandwrite -m -p --input-size="$SIZE" "$ROOTFS_DEV" "$IMG" || fail "nandwrite failed"

sync
log "write complete; verifying readback"

# Read back the head and tail megabytes with nanddump and compare hashes.
SRC_HEAD=$(dd if="$IMG" bs=1 count=$VERIFY_SIZE 2>/dev/null | sha256sum | awk '{print $1}')
DST_HEAD=$(nanddump -s 0 -l $VERIFY_SIZE -a "$ROOTFS_DEV" 2>/dev/null | sha256sum | awk '{print $1}')
[ -n "$SRC_HEAD" ] && [ "$SRC_HEAD" = "$DST_HEAD" ] || fail "readback mismatch (head)"
log "head readback OK"

TAIL_OFF=$((SIZE - VERIFY_SIZE))
[ "$TAIL_OFF" -lt 0 ] && TAIL_OFF=0
SRC_TAIL=$(dd if="$IMG" bs=1 skip=$TAIL_OFF count=$VERIFY_SIZE 2>/dev/null | sha256sum | awk '{print $1}')
DST_TAIL=$(nanddump -s $TAIL_OFF -l $VERIFY_SIZE -a "$ROOTFS_DEV" 2>/dev/null | sha256sum | awk '{print $1}')
[ -n "$SRC_TAIL" ] && [ "$SRC_TAIL" = "$DST_TAIL" ] || fail "readback mismatch (tail)"
log "tail readback OK"

# The selected image flashed and verified cleanly. Remove the selection file so
# a later boot never re-flashes a stale selection; the MainOS app writes a
# fresh one for each install.
if [ -f "$SELECTION" ]; then
    rm -f "$SELECTION" && log "selection file removed after readback OK" || log "could not remove selection file"
fi
sync

# Flip the boot flag to land on the newly written MainOS slot.
log "flipping boot flag to MainOS"
set_boot_mainos || fail "cannot flip boot flag"

rm -f "$FAIL"
log "INSTALL OK"
sync
log "rebooting into MainOS"
reboot -f
