#ifndef DISC_SQUASH_H
#define DISC_SQUASH_H
/* Validate a plain (non-encrypted) SquashFS 4.0 image file. Returns NULL on
 * success with an 8-hex-digit CRC32 fingerprint in digest[21], otherwise a
 * short reason. The CRC32 is a cheap, screen-friendly identifier, not a
 * signature or integrity check. Used for both the SD rootfs and recovery. */
const char *squashfs_check(const char *path, long long max_bytes, char digest[21]);
#endif
