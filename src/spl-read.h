/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef DISC_SPL_READ_H
#define DISC_SPL_READ_H

#include <linux/major.h>
#include <mtd/mtd-user.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include "image.h"

#define PAGE_BYTES 2048u
#define MIB (1024u * 1024u)
#define SPL_BYTES (2 * MIB)
_Static_assert(BLOCK_SIZE_BYTES == 64 * PAGE_BYTES, "DISC eraseblock");

/* Match the complete Cloner layout in the live kernel. Neither mtd index
 * nor the partition bytes alone establish the physical erase address. */
static inline int layout_matches(void) {
    static const struct { const char *name; unsigned mib; } parts[] = {
        {"uboot", 2}, {"kernel", 8}, {"rootfs", 128}, {"kernel2", 8},
        {"rootfs2", 25}, {"ota", 1}, {"mac", 1}, {"userdata", 83}
    };
    FILE *f = fopen("/proc/mtd", "re");
    if (!f) return 0;
    char line[80], want[80], path[64];
    int ok = fgets(line, sizeof line, f) && !strcmp(line, "dev:    size   erasesize  name\n");
    unsigned offset = 0;
    for (unsigned i = 0; ok && i < sizeof parts / sizeof *parts; ++i) {
        unsigned size = parts[i].mib * MIB;
        snprintf(want, sizeof want, "mtd%u: %08x %08x \"%s\"\n", i, size,
                 BLOCK_SIZE_BYTES, parts[i].name);
        if (!fgets(line, sizeof line, f) || strcmp(line, want)) {
            ok = 0;
            break;
        }
        snprintf(path, sizeof path, "/sys/class/mtd/mtd%u/offset", i);
        FILE *attr = fopen(path, "re");
        if (!attr) {
            ok = 0;
            break;
        }
        snprintf(want, sizeof want, "%u\n", offset);
        ok = fgets(line, sizeof line, attr) && !strcmp(line, want) &&
             fgetc(attr) == EOF && !ferror(attr);
        if (fclose(attr)) ok = 0;
        offset += size;
    }
    ok = ok && fgetc(f) == EOF && !ferror(f);
    return !fclose(f) && ok;
}

/* Reading through the bound driver does not authorize a flash operation.
 * Callers that need a specific chip must separately check its profile. */
static inline const char *boot_node(int fd, unsigned *spare) {
    struct stat st;
    struct mtd_info_user m;
    if (fstat(fd, &st) || !S_ISCHR(st.st_mode) || st.st_rdev != makedev(MTD_CHAR_MAJOR, 0) ||
        ioctl(fd, MEMGETINFO, &m) || m.type != MTD_NANDFLASH || m.flags != MTD_CAP_NANDFLASH ||
        m.size != SPL_BYTES || m.erasesize != BLOCK_SIZE_BYTES || m.writesize != PAGE_BYTES || !m.oobsize)
        return "Wrong or inaccessible boot device";
    *spare = m.oobsize;
    return NULL;
}

static inline int clean_ecc(int fd) {
    struct mtd_ecc_stats s;
    if (ioctl(fd, ECCGETSTATS, &s)) return 0;
    if (!s.failed && !s.corrected && !s.badblocks && !s.bbtblocks) return 1;
    fprintf(stderr, "ECC mtd0: failed=%u corrected=%u bad=%u bbt=%u\n",
            s.failed, s.corrected, s.badblocks, s.bbtblocks);
    return 0;
}

/* Check the driver's bad-block table AND the spare markers. The kernel's
 * in-memory table need not reflect a new marker. No logical boot view. */
static inline int good_block(int fd, off_t start) {
    _Static_assert(sizeof start == 8, "MEMGETBADBLOCK requires a 64-bit offset");
    if (ioctl(fd, MEMGETBADBLOCK, &start)) return 0;
    for (unsigned i = 0; i < 2; ++i) {
        unsigned char marker = 0;
        struct mtd_oob_buf64 oob = {.start = start + i * PAGE_BYTES,
            .length = 1, .usr_ptr = (uintptr_t)&marker};
        if (ioctl(fd, MEMREADOOB64, &oob) || oob.length != 1 || marker != 0xff)
            return 0;
    }
    return 1;
}

static inline const char *read_physical_boot(int fd, unsigned char boot[static SPL_BYTES]) {
    if (!clean_ecc(fd)) return "Cannot confirm clean SPL ECC";
    for (unsigned pos = 0; pos < SPL_BYTES; pos += BLOCK_SIZE_BYTES) {
        if (!good_block(fd, pos)) return "Bad or unreadable boot block";
        if (pread(fd, boot + pos, BLOCK_SIZE_BYTES, pos) != BLOCK_SIZE_BYTES)
            return "Cannot read boot partition";
    }
    return clean_ecc(fd) ? NULL : "SPL ECC check failed";
}

#endif
