#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "squash.h"

/* CRC32 (IEEE 802.3, the zlib/PNG polynomial). Computed over the whole image
 * as a short, screen-friendly fingerprint. It is NOT a signature and NOT a
 * full integrity check - the SquashFS superblock validation below is what
 * guards the flash. CRC32 is chosen over SHA256 because it is far cheaper on
 * this CPU and yields an 8-hex-digit string that fits inside the round UI
 * without clipping. */
static uint32_t crc32_update(uint32_t crc, const unsigned char *buf, size_t len) {
    static uint32_t table[256];
    static int built = 0;
    if (!built) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        built = 1;
    }
    crc ^= 0xffffffffu;
    for (size_t i = 0; i < len; ++i) crc = table[(crc ^ buf[i]) & 0xff] ^ (crc >> 8);
    return crc ^ 0xffffffffu;
}

/* The SquashFS 4 superblock is little-endian. The digest is for the owner to
 * compare; it is NOT a signature or a filesystem integrity check. */
static const char *inspect(int fd, long long max_bytes, char digest[21]) {
    struct stat st;
    unsigned char header[96];
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) return "Not a regular file";
    if (st.st_size <= 0 || st.st_size > max_bytes) return "Image too large";
    if (pread(fd, header, 96, 0) != 96) return "Short read";
    if (memcmp(header, "hsqs", 4) || memcmp(header + 28, "\004\0\0\0", 4)) return "Need SquashFS 4.0";
    uint32_t block;
    uint64_t used;
    memcpy(&block, header + 12, sizeof block);
    memcpy(&used, header + 40, sizeof used);
    if (used < 96 || used > (uint64_t)st.st_size || block < 4096 || block > 1048576 ||
        (block & (block - 1))) return "Bad superblock";
    static unsigned char buf[65536];
    uint32_t crc = 0;
    off_t pos = 0;
    int ok = 1;
    while (ok && pos < st.st_size) {
        ssize_t n = pread(fd, buf, sizeof buf, pos);
        if (n <= 0) { ok = 0; break; }
        crc = crc32_update(crc, buf, (size_t)n);
        pos += n;
    }
    ok = ok && pos == st.st_size;
    if (!ok) return "Image read failed";
    sprintf(digest, "%08X", crc);
    return NULL;
}

const char *squashfs_check(const char *path, long long max_bytes, char digest[21]) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return "Cannot open image";
    const char *error = inspect(fd, max_bytes, digest);
    close(fd);
    return error;
}