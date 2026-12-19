<p align="center">
  <img src="icon.png" alt="Disc Custom Firmware Installer icon" width="128" height="128">
</p>
<h1 align="center">Disc Custom Firmware Installer</h1>

<p>On-device firmware installer for the SNOWSKY DISC.</p>

<p><strong>Warning:</strong> This app replaces the stock recovery and can overwrite the operating system. An incompatible image or interrupted write can leave the player unable to boot.</p>

Flow:

1. Run the app from the SD card. It installs the custom recovery rootfs (`recovery-rootfs.squashfs`) to the recovery partition (rootfs2 / mtd4) and flips the boot flag to the recovery slot.
2. Reboot. The device boots the custom recovery, which replaces FiiO's recovery launch hook.
3. The custom recovery flashes `rootfs.squashfs` from the SD card to the MainOS rootfs partition (rootfs / mtd2) while MainOS is offline, verifies the readback (head and tail), flips the boot flag back to MainOS, and reboots into the new system.

## SD card layout

The card must contain, at its root:

- the app folder from `disc-custom-firmware-installer.zip` (`disc-custom-firmware-installer/` with the executable, `app.json`, `icon.png`, and `recovery-rootfs.squashfs`);
- `rootfs.squashfs`: the plain custom MainOS rootfs image, <= 120 MiB, SquashFS 4.0, at the card root.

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