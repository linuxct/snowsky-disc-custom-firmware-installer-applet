#ifndef DISC_SESSION_H
#define DISC_SESSION_H
/* On-device operations for the custom-firmware installer. The app runs as
 * root inside MainOS; these helpers validate images and drive the NAND and
 * boot flag through FiiO's own mtd helper script. */

/* Returns NULL on success, otherwise a short reason. Verifies the SquashFS
 * header and size, and returns an 8-hex-digit CRC32 fingerprint in digest.
 * No flash writes. */
const char *inspect_image(const char *path, long long max_bytes, char digest[21]);

/* Dump the given mtd partition to a backup file on the SD card before it gets
 * overwritten. Returns NULL on success, otherwise a short reason. */
const char *backup_partition(const char *label, const char *backup_path);

/* Flash a plain SquashFS image to the given mtd partition label, verify the
 * readback, then write the boot flag. Returns NULL on success, otherwise a
 * short reason. Never returns while the device is still running MainOS. */
const char *flash_and_boot(const char *image, const char *label, const char *flag);

/* Erase the recovery partition (rootfs2) and write back a raw mtd dump
 * (recovery-backup.mtd) produced by backup_partition, then flip the boot flag
 * to MainOS. Restores the stock recovery. Returns NULL on success, otherwise
 * a short reason. */
const char *restore_recovery(const char *backup_path);

/* True if path looks like a zip (PK\003\004). */
int is_zip(const char *path);
#endif
