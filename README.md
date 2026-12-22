<p align="center">
  <img src="assets/icon.png" alt="Disc Custom Firmware Installer icon" width="128" height="128">
</p>
<h1 align="center">Disc Custom Firmware Installer</h1>

Install a custom MainOS on the SNOWSKY DISC from an SD card.

[Download the installer](https://github.com/linuxct/snowsky-disc-custom-firmware-installer-applet/releases/latest/download/disc-custom-firmware-installer.zip) · [Installation stopped?](#if-installation-stops) · [Recovery only](#recovery-only)

> **This replaces recovery, then MainOS.** A verified image can still fail to boot. There is no automatic rollback after a completed install.

## Before you start

- **Player:** stock NAND layout, battery above 40% or USB power connected.
- **SD card:** leave 128 MiB free for the previous MainOS, plus 16 MiB for a stock recovery backup.
- **MainOS:** a trusted, unencrypted LZO SquashFS 4.0 image for your kernel, up to 120 MiB.

## SDCR build

Choose **`disc-custom-firmware-installer-sdcr.zip`** for [Snowsky Disc Custom Recovery](https://github.com/linuxct/snowsky-disc-custom-recovery). This is an experimental alternative to the minimal installer above. The two-boot install has not been verified on hardware. Extract **one** ZIP at the card root, replacing the whole applet folder.

Tap **VOL+ / VOL−** for one row or hold to scroll. **PLAY** selects once per press. Confirmations start on **Cancel**. Tapping a write action highlights it; press **PLAY** to approve.

- **Install firmware** — select **I agree** to allow installation of SDCR. Choose a `.squashfs` from the card root or applet folder, check its SHA-256 and confirm the installation. The applet installs and verifies SDCR, then restarts. SDCR backs up MainOS and installs the chosen image automatically. Leave the card inserted through both reboots.
- **Install SDCR** — replace the Recovery filesystem and kernel only. MainOS, SPL and the boot selection stay unchanged.
- **Reboot to recovery** — opens the menu without installing anything. Available only when installed Recovery matches this build of SDCR and no install is pending.
- **Restore stock** — restores a matching stock filesystem from `backup/Recovery/` or the old `recovery-backup.mtd` at the card root, plus the original Recovery kernel from the installer.

Keep both `.bin` files in the applet folder. The applet verifies the kernel and filesystem together before booting SDCR. If a Recovery write stops, stay in MainOS and retry **Install SDCR** or **Restore stock** with the complete package.

In SDCR, **Backup** and **Restore** let you choose MainOS, Recovery, SPL or userdata. Restore opens in that partition’s folder. Select `..` to browse the rest of the card. Older backups still work.

Keep each pair together, for example `backup/MainOS/2026-12-22T09-54-00Z.squashfs` and `2026-12-22T09-54-00Z.squashfs.sha256.txt`. The time is UTC from the player’s clock. A checksum detects corruption, not malicious changes. Only restore trusted backups.

- **Userdata** is unencrypted and contains private files. Restoring it replaces current data. If interrupted, retry with the same backup.
- **Recovery** can replace itself only when running from RAM. Restoring stock removes SDCR.
- **SPL** accepts only the recognized stock or custom image. Losing power during an SPL write can prevent boot.

If installation stops in SDCR, use **Retry**, **Choose image** or **Restore**. **Boot MainOS** is available only before any erase attempt. Wait for **Safe to remove SD** before changing cards.

The instructions below describe **`disc-custom-firmware-installer.zip`** with minimal recovery.

## Install MainOS

1. Extract the ZIP to the SD card root. When updating, replace the whole `disc-custom-firmware-installer/` folder.
2. Put your `.squashfs` file at the card root or in the applet folder. If available, put the publisher’s `.sha256` file beside it.
3. Open **Disc CFW Installer** and press **PLAY**. Use **VOL+ / VOL-** to browse images and **PLAY** to select.
4. Compare the scrolling SHA-256 with the publisher’s hash. Press **PLAY** to install or **VOL+** to exit.

**Keep the player on and the card inserted through both reboots.** The first boots recovery, which backs up MainOS before writing. The second boots the verified image.

## If installation stops

| Screen | What to do |
| --- | --- |
| Battery warning | Connect USB power. `CANNOT READ BATTERY` means the charge is unknown. |
| **MAINOS UNCHANGED** | Press **PLAY** to boot the existing OS or **VOL+** to retry the original image. |
| **SAFE TO REMOVE SD** | An erase may have started. Press **PLAY** to retry, or **VOL+** to restore the previous MainOS if offered. |

To restore, check the backup hash and press **PLAY**. Wait 45 seconds to cancel. Restore is available only during a failed install with a verified backup.

<details>
<summary>Replace the SD card or retry with another image</summary>

Wait for **SAFE TO REMOVE SD** before removing the card.

- **Retry:** put the original image back at the same path.
- **Replace:** name the new image `RETRY.SQUASHFS` at the card root. Remove it to use the original again.
- **Restore:** copy the matching `mainos-backups/<SHA-256>.squashfs` to the new card without changing its path.

Reinsert the card. Press **PLAY** to retry or **VOL+** to restore. A different image needs a second **PLAY** press after you check its hash.

If PLAY does not respond, leave the card out for at least three seconds, add an empty `RETRY.TXT` at the card root and reinsert it. This can only retry, not approve a replacement or restore.

</details>

## Recovery only

Open the applet in MainOS and press **VOL-**. Neither option writes MainOS.

- **PLAY → PLAY:** reinstall the bundled recovery.
- **VOL-:** restore stock recovery from `recovery-backup.mtd` at the card root. The applet verifies that it contains stock recovery v18 before writing.

The installer never overwrites an existing recovery backup. It creates one only when the installed recovery matches stock v18. A custom recovery is replaced without a new backup.

## Reporting a problem

Attach both logs from the card root, including failed attempts:

- `disc-install.log` — Recovery writes and stock restores (`mtd4`, plus `mtd3` for SDCR).
- `disc-recovery.log` — MainOS backups, writes, retries and restores (`mtd2`).

`skipped` means the block already matched. `result=verified` means every block, the full boot-device SHA-256 and the block map passed.

## Technical details

<details>
<summary>Image compatibility and building from source</summary>

MainOS needs executable `/linuxrc` and `/sbin/init` and readable `/etc/inittab`. For `example.squashfs`, name the checksum `example.squashfs.sha256`. Use 64 hex digits or one `sha256sum` line.

The bundled recovery uses firmware 2.73. With no pending install it starts FiiO’s updater. `discfw-flasher install` and `restore-stock` require unmodified stock recovery v18.

Install the Ingenic MIPS toolchain, host C and OpenSSL development packages, `squashfs-tools`, `zip`, `unzip`, `curl` and Python 3.11+ with PyCryptodome. Place `snowsky-disc-sdk` beside this repository for the minimal installer. Pinned device libraries are fetched automatically.

```sh
make test
make
```

The minimal installer ZIP is `.build/disc-custom-firmware-installer.zip`.

For SDCR, also install CMake, fakeroot, FontTools, `CairoSVG==2.8.2` and Cairo (`libcairo2` on Ubuntu), and authenticate `gh`. Local builds and CI use the latest stable SDCR release. If there is none, they build the latest commit on SDCR’s `main` against the latest stable OTA. A failed lookup or verification stops the build. See `SOURCE_COMMIT` in `sdcr-build-info.txt` beside the ZIP.

- `make sdcr` builds `.build/sdcr/disc-custom-firmware-installer.zip`.
- `make sdcr-test` also runs the handoff and display tests (requires Bubblewrap and `qemu-mipsel-static`).
- `python3 scripts/release_sdcr_installer.py` runs those tests and writes the release package to `.build/sdcr-release/`.

Optional: `bash scripts/build-dropbear-rootfs.sh stock-2.73.squashfs custom.squashfs` adds the DiscSSH startup hook to a stock MainOS image.

</details>

Thanks to [Oleg Antonyan](https://github.com/olegantonyan) for [reporting the bad-block issue](https://github.com/linuxct/snowsky-disc-custom-firmware-installer-applet/issues/1) and documenting the DISC’s NAND behavior in [discfw](https://github.com/olegantonyan/discfw).

[AGPL-3.0](LICENSE) applies to the installer, not to FiiO firmware.
