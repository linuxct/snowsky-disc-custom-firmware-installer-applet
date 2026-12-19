<p align="center">
  <img src="icon.png" alt="Disc Custom Firmware Installer icon" width="128" height="128">
</p>
<h1 align="center">Disc Custom Firmware Installer</h1>

<p>On-device firmware installer for the SNOWSKY DISC.</p>

<p><strong>Warning:</strong> This app replaces the stock recovery and can overwrite the operating system. An incompatible image or interrupted write can leave the player unable to boot.</p>

Flow:

1. Run the app from the SD card. It scans the SD card for every `.squashfs` file (in the app folder and at the card root) and lets you **choose which one to flash** with the volume buttons (PLAY installs the highlighted image). Your selection is saved to the card and honored by the recovery, so you can flash any plain SquashFS image you place on the card — not just a fixed filename.
2. The app installs the custom recovery rootfs (`recovery-rootfs.squashfs`) to the recovery partition (rootfs2 / mtd4), records your selected image, and flips the boot flag to the recovery slot.
3. Reboot. The device boots the custom recovery, which replaces FiiO's recovery launch hook.
4. The custom recovery flashes **the image you selected** from the SD card to the MainOS rootfs partition (rootfs / mtd2) while MainOS is offline, verifies the readback (head and tail), flips the boot flag back to MainOS, and reboots into the new system.

## Choosing what to flash

Any file ending in `.squashfs` that you put on the SD card — in the app folder or at the card root — is offered in the installer's selection screen. Use **VOL+ / VOL-** to switch between the detected images and **PLAY** to install the highlighted one. The image must be a plain (non-encrypted) SquashFS 4.0 image no larger than 120 MiB. The recovery image itself (`recovery-rootfs.squashfs`) is never offered, since it is the recovery, not a MainOS payload.

## SD card layout

The card must contain, at its root:

- the app folder from `disc-custom-firmware-installer.zip` (`disc-custom-firmware-installer/` with the executable, `app.json`, `icon.png`, and `recovery-rootfs.squashfs`);
- one or more plain custom MainOS rootfs images (`*.squashfs`, <= 120 MiB, SquashFS 4.0), either at the card root or inside the app folder. The installer lets you pick which one to flash.

## Build

```sh
make                                   # builds the app -> disc-custom-firmware-installer.zip
bash build-recovery.sh <stock-recovery-rootfs.squashfs> <out>   # builds the custom recovery image
bash build-dropbear-rootfs.sh <stock-main-rootfs.squashfs> <out>  # builds the dropbear-built-in MainOS rootfs
```

## How it stays clean

- No FiiO signature mechanism is bypassed; nothing signed is modified.
- MainOS is never written while live: flashing happens only after the device has rebooted into the recovery slot.
- The stock recovery binary is kept as a fallback: a card without `rootfs.squashfs` leaves the device behaving like stock recovery.

## License

Disc Custom Firmware Installer is licensed under the [GNU Affero General Public License v3.0 (AGPL-3.0)](LICENSE). This license does not cover FiiO firmware.