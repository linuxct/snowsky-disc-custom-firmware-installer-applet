<p align="center">
  <img src="icon.png" alt="Disc Custom Firmware Installer icon" width="128" height="128">
</p>
<h1 align="center">Disc Custom Firmware Installer</h1>

<p>On-device firmware installer for the SNOWSKY DISC.</p>

<p><strong>Warning:</strong> This app replaces the stock recovery and can overwrite the operating system. An incompatible image or interrupted write can leave the player unable to boot.</p>

## Before installing

- Use a DISC with the stock NAND layout. The bundled recovery is built from firmware 2.73. Custom installation and stock restore do not require any particular installed recovery version. Reinstall the applet from the new package so the player picks up its updated power-button settings.
- Charge above 40% or connect external power. Leave the card inserted and do not reset or disconnect the player while writing.
- Leave at least 128 MiB free on the card for the previous MainOS, plus 16 MiB if you also need a stock recovery backup. Keep the card until the installation has finished.
- Put the extracted `disc-custom-firmware-installer/` folder at the SD-card root. Put your MainOS `.squashfs` files there or inside the app folder. Do not mix the executable and recovery image from different packages.
- If the publisher provides a SHA-256, put it next to the image as `<image>.sha256` (for example `rootfs.squashfs.sha256`). Use the 64 hex digits alone or a single `sha256sum` line naming that file. A mismatch or malformed file stops installation. This also applies to `RETRY.SQUASHFS.sha256`. Without a checksum file, compare the displayed hash yourself.
- Use only a **trusted** MainOS image compatible with the installed kernel. It must be an unencrypted LZO SquashFS 4.0 filesystem no larger than 120 MiB with executable `/linuxrc`, `/sbin/init` and a readable `/etc/inittab`. The checks cannot guarantee a successful boot. The confirmation screen scrolls through all 64 digits of the file's SHA-256 hash. This identifies the file but does not authenticate its publisher.

## Installation

1. Choose **PLAY** to install. If there are multiple images, use **VOL+ / VOL-** to cycle and **PLAY** to select. Confirm the fingerprint with **PLAY** or exit with **VOL+**.
2. Confirming installation replaces the current recovery. If `recovery-backup.mtd` already exists at the card root, the installer leaves it untouched without checking its contents. Otherwise it saves a backup **only** if the installed recovery matches the known stock v18 image. Custom or unrecognized recoveries are replaced without a backup. Keep a second copy of your stock backup off the card.
3. The app installs and verifies custom recovery, records the selected path, size and SHA-256 on the player, and reboots into recovery. Only recovery writes MainOS. Both stages check usable NAND capacity, skip known bad blocks and verify the full image as the kernel reads it before switching boot slots.
4. MainOS checks the boot files before reboot. Recovery verifies the selected file's size and full SHA-256 without mounting the image. Before erasing MainOS, recovery backs up the old filesystem through its last 128 KiB block to `mainos-backups/<SHA-256>.squashfs` on the card. The raw NAND and kernel boot views must agree, and the saved file must match. Recovery reuses an identical backup and never overwrites an existing one. If it cannot verify a backup, it stops **before erasing MainOS**.
5. After the new image passes NAND verification the player reboots into MainOS. The installed custom recovery and the backup file remain. A completed install clears the restore option; the file alone cannot trigger a restore.

## If installation stops

- **CANNOT READ BATTERY** means recovery could not verify the charge, not that it measured a low battery. **BATTERY 40% OR LESS** means it did measure a low charge. Connect USB power and keep it connected. On **MAINOS UNCHANGED**, recovery rechecks power every five seconds before offering **PLAY: BOOT MAINOS**. On the retry screen press **PLAY** to recheck.
- **MAINOS UNCHANGED**: press **PLAY: BOOT MAINOS** to cancel, or **VOL+: RETRY** to recheck and install the original file without reinstalling recovery. This also applies if a reboot interrupted image checks. A held key, timeout or file on the card cannot authorize returning to MainOS.
- **PLAY: RETRY**: a MainOS erase may have started. Even if the first erase reported an error, recovery will not offer to boot a possibly partial MainOS. Check power and press **PLAY** to retry. Each attempt remounts the card, rechecks the full image and skips NAND blocks already containing the correct data. A later card error cannot re-enable cancellation.
- **VOL+: RESTORE**: after an erase attempt, use this instead of retrying to return to the previous MainOS. Check the scrolling backup SHA-256 and press **PLAY: RESTORE** to confirm, or wait 45 seconds to cancel. Recovery checks the backup against the size and SHA-256 saved on the player, restores it, verifies NAND and the installed boot files, then selects MainOS. A failed or interrupted restore stays in recovery. You can try again, including after a restart.
- If the original card fails, copy the matching backup into `mainos-backups/` on another card without renaming it. Restoring does not need the failed installation image. `RETRY.SQUASHFS` and `RETRY.TXT` cannot authorize a restore. An older install that had already started erasing without a verified backup offers retry only.

Check `disc-install.log` for recovery writes (`mtd4`, including reinstalls and stock restores) and `disc-recovery.log` for MainOS writes (`mtd2`). Each flash attempt logs counts in 128 KiB blocks. `rewritten` and `skipped` (already matched) add up to `raw_verified`. `erase_attempts` includes failed erases and `retries` counts extra attempts on the same block. `bad_blocks` covers the entire partition, not just the image. `boot_read` counts blocks read through the kernel boot device. Only `result=verified` confirms that the full SHA-256 and final block map also passed.

On a verification failure, keep the log from **both the failed attempt and any retry**. `Flash` gives the expected image SHA-256, `Verify` gives the full boot-device SHA-256, and `Mismatch` identifies the first differing block (zero-based logical and physical indexes). `Diagnostic` compares a fresh raw NAND read with those block hashes: `raw_matches=source` means only the boot read differed, `boot` means both NAND reads disagreed with the image in the same way, and `neither` means all three differed. A diagnostic read never overrides a failed verification.

A failing NAND, unreadable recovery or interrupted boot-flag write may require external repair. There is no trial boot or automatic MainOS rollback. Unlike [discfw updates](https://github.com/olegantonyan/discfw/blob/master/docs/DEVELOPMENT.md#test-without-flashing), this installer writes from recovery and cannot test the new operating system before committing it to NAND.

### Replacing a failed card or image

1. Wait for **SAFE TO REMOVE SD**. Never remove the card while installing. You can use another card.
2. Copy the original file back to its original path, or put a trusted replacement at the card root named **`RETRY.SQUASHFS`**. That name takes priority only on post-erase retries. Remove it to use the original path again.
3. Reinsert the card and press **PLAY: RETRY**. If the bytes differ from the original, the SHA-256 scrolls through all 64 digits and pauses at each end. Compare it against a trusted copy and press **PLAY: USE IMAGE** to approve. Wait 45 seconds to cancel. A different file at the original path alone is never approved.
4. Recovery reopens and hashes the approved replacement again before writing. It verifies NAND readback, then mounts the installed replacement read-only to check its boot files before switching to MainOS. Any failure leaves recovery selected for another attempt. Approval does not survive a reboot.

If PLAY does not respond on the retry screen, remove the card for at least three seconds, create an empty `RETRY.TXT` at its root and reinsert it. Recovery consumes the file before retrying. It cannot approve a different image or authorize returning to MainOS. Older builds that say **USE ORIGINAL SD** do not support this procedure.

When no custom install is pending, recovery launches FiiO's original updater. A loose `rootfs.squashfs` or an old `install-file-selection.txt` cannot trigger a flash. `discfw-flasher install` and `restore-stock` require an unmodified FiiO recovery 18. Keeping the stock modules and radio firmware does not satisfy that check.

## Recovery only

Launch the applet from MainOS and choose **VOL-: RECOVERY**. Neither option requires a MainOS image.

- **PLAY: REINSTALL**, then **PLAY: CONFIRM** replaces recovery with the copy bundled with this applet. Use this after returning from a failed check to install a corrected recovery. The app verifies the package and NAND readback, preserves stock backups as above and returns to the player. It does not select recovery for boot or schedule a MainOS installation.
- **VOL-: RESTORE STOCK** appears when `recovery-backup.mtd` is at the card root. The app checks the backup against stock v18 before writing. Older partition dumps, including ones shortened by whole bad blocks, qualify only when the complete stock filesystem matches. Restoration verifies the write and reboots into the existing MainOS.

## Build

Use the Ingenic MIPS toolchain, sibling `snowsky-disc-sdk` and `ota-automation` repositories, `squashfs-tools`, `gh`, `zip`, Python with PyCryptodome, and host C and OpenSSL development packages.

```sh
make test                              # host image, NAND and failure simulations
make                                   # build both stages and the installer ZIP
bash build-dropbear-rootfs.sh <stock-main-rootfs.squashfs> <out>
```

The build fetches stock recovery 18 from the archived 2.73 OTA if `.build/stock-recovery.squashfs` is absent. It rejects a different stock recovery.

Thanks to [Oleg Antonyan](https://github.com/olegantonyan) for [reporting the bad-block and verification risks](https://github.com/linuxct/snowsky-disc-custom-firmware-installer-applet/issues/1) and documenting the DISC's [NAND behavior in discfw](https://github.com/olegantonyan/discfw/blob/master/docs/HARDWARE.md#flash).

## License

Disc Custom Firmware Installer is licensed under the [GNU Affero General Public License v3.0 (AGPL-3.0)](LICENSE). This license does not cover FiiO firmware.