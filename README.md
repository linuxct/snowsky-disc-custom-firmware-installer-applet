<p align="center">
  <img src="assets/icon.png" alt="Disc Custom Firmware Installer icon" width="128" height="128">
</p>
<h1 align="center">Disc Custom Firmware Installer</h1>

Install custom firmware or [Snowsky Disc Custom Recovery (SDCR)](https://github.com/linuxct/snowsky-disc-custom-recovery) on the SNOWSKY DISC from an SD card.

[Download the installer](https://github.com/linuxct/snowsky-disc-custom-firmware-installer-applet/releases/latest/download/disc-custom-firmware-installer.zip) · [Installation stopped?](#if-installation-stops) · [Emergency rescue](#emergency-rescue)

> **Install firmware** replaces Recovery, then MainOS. A verified image can still fail to boot. There is no automatic rollback after a completed install.

## Before you start

- **Player:** stock NAND layout, battery above 40% or USB power connected. Installs require a reviewed NAND profile supported by the target kernel. The applet never writes the SPL.
- **SD card:** leave 128 MiB free for the previous MainOS, plus 24 MiB for the original Recovery kernel and filesystem.
- **MainOS:** a trusted, unencrypted LZO SquashFS 4.0 image for your kernel, up to 120 MiB.

## Install the applet

Extract **`disc-custom-firmware-installer.zip`** to the SD card root, replacing the whole applet folder. Open **CFW Installer** in FiiO MainOS.

Tap **VOL+ / VOL−** for one row or hold to scroll. **PLAY** selects once per press. Confirmations start on **Cancel**. Tapping a write action highlights it; press **PLAY** to approve.

## Install MainOS

1. Put your `.squashfs` at the card root or in the applet folder. If available, put the publisher’s `.sha256` file beside it.
2. Choose **Install firmware** and select **I agree** to allow installation of SDCR.
3. Choose the image, check its SHA-256 and confirm. The applet installs and verifies SDCR, then restarts.

**Keep the player on and the card inserted through both reboots.** SDCR backs up MainOS, installs the selected image and reboots into it.

## Recovery only

- **Install SDCR** — replace the Recovery filesystem and kernel only. MainOS, SPL and the boot selection stay unchanged.
- **Reboot to recovery** — opens the menu without installing anything. Available only when installed Recovery matches this build of SDCR and no install is pending.
- **Restore stock** — appears only when the card has both a verified original kernel and a matching filesystem. The old `recovery-backup.mtd` at the card root still works for the filesystem.

Both install options save recognized FiiO originals before writing Recovery. Existing backups are never overwritten. If you already installed SDCR without a kernel backup, use [emergency rescue](#emergency-rescue) to return to stock.

For the optional PLAY shortcut, open **Install Custom SPL** in SDCR. Installer v0.6.0 includes SDCR v0.3.0, which can patch the [December, March and July bootloaders](https://github.com/linuxct/snowsky-disc-custom-recovery#spl-compatibility) without changing their revision. Emergency rescue restores the July 2026 SPL unless you choose **Keep current SPL**.

If a Recovery write stops, stay in MainOS and retry **Install SDCR** or **Restore stock** with the complete package.

## Backups

The applet saves the original kernel in `backup/RecoveryKernel/` and the filesystem in `backup/Recovery/`. SDCR uses `backup/MainOS/`, `backup/Recovery/`, `backup/SPL/` and `backup/userdata/`. **Restore** opens in the selected folder. Select `..` to browse the rest of the card.

Keep each pair together, for example `backup/MainOS/2026-12-22T09-54-00Z.squashfs` and `2026-12-22T09-54-00Z.squashfs.sha256.txt`. The time is UTC from the player’s clock. A checksum detects corruption, not malicious changes. Only restore trusted backups.

- **Userdata** is unencrypted and contains private files. Restoring it replaces current data. If interrupted, retry with the same backup.
- **Recovery** in SDCR restores only the filesystem and requires running from RAM. Use the applet’s **Restore stock** for both parts.
- **SPL**: Choose **Backup SPL → Save backup** in the applet, or **Backup → SPL → Save backup** in SDCR. Neither needs a recognized chip or bootloader to save a clean 2 MiB copy. SDCR won’t replace an unknown SPL or restore an unknown backup.

If your player isn't recognized, [report it to SDCR](https://github.com/linuxct/snowsky-disc-custom-recovery/issues/new) with your firmware version and the error. If you’re comfortable sharing them, attach only the `.bin` from `backup/SPL/` and its `.sha256.txt`, never userdata or a full device dump.

## If installation stops

In SDCR, use **Retry**, **Choose image** or **Restore**. **Boot MainOS** is available only before any erase attempt. Wait for **Safe to remove SD** before changing cards.

## Emergency rescue

Keep `sdcr-rescue.zip` and `sdcr-rescue.zip.sha256` from the [same release](https://github.com/linuxct/snowsky-disc-custom-firmware-installer-applet/releases/latest) on your computer. If the player won't boot, follow the [USB rescue instructions](https://github.com/linuxct/snowsky-disc-custom-recovery#emergency-rescue) for Windows, macOS or Linux. This restores the original bootloader and Recovery, not MainOS.

## Reporting a problem

Attach both logs from the card root, including failed attempts:

- `disc-install.log` — Recovery kernel and filesystem writes and stock restores.
- `disc-recovery.log` — MainOS backups, writes, retries and restores.

`skipped` means the block already matched. `result=verified` means every block, the full boot-device SHA-256 and the block map passed.

## Technical details

<details>
<summary>Image compatibility and building from source</summary>

MainOS needs executable `/linuxrc` and `/sbin/init` and readable `/etc/inittab`. For `example.squashfs`, name the checksum `example.squashfs.sha256`. Use 64 hex digits or one `sha256sum` line.

Install the Ingenic MIPS toolchain, host C and OpenSSL development packages, `squashfs-tools`, `zip`, `unzip`, `curl`, CMake, fakeroot, Cairo and Python 3.11+ with PyCryptodome, FontTools, `CairoSVG==2.8.2` and `unicorn==2.1.4`. Authenticate `gh`.

```sh
make test
make
```

The installer is `.build/disc-custom-firmware-installer.zip`. Local builds and CI use the latest stable SDCR release. If there is none, they build the latest commit on SDCR’s `main` against the latest stable OTA. A failed lookup or verification stops the build. See `SOURCE_COMMIT` in `sdcr-build-info.txt` beside the ZIP.

`make sdcr-test` also runs the handoff and display tests (requires Bubblewrap and `qemu-mipsel-static`).

`python3 scripts/release_sdcr_installer.py` runs those tests and stages both ZIPs for release. When building SDCR from source and the OTA omits the bootloader, set `SPL_STOCK` to the absolute path of the verified factory boot image.

Optional: `bash scripts/build-dropbear-rootfs.sh stock-2.73.squashfs custom.squashfs` adds the DiscSSH startup hook to a stock MainOS image.

</details>

Thanks to [Oleg Antonyan](https://github.com/olegantonyan) for reporting the [bad-block issue and NAND variants](https://github.com/linuxct/snowsky-disc-custom-firmware-installer-applet/issues/1#issuecomment-7950707987) and documenting the DISC’s NAND behavior in [discfw](https://github.com/olegantonyan/discfw).

[AGPL-3.0](LICENSE) applies to the installer, not to FiiO firmware.
