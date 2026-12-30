#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/major.h>
#include <mtd/mtd-user.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include "image.h"
#include "nand.h"
#ifdef SDCR_BUILD
#include "boot-flag.h"
#include "session.h"
#include "nand-profile.h"
#include "spl-read.h"
/* Serialized like the flash buffers. A probe and an exported snapshot
 * never coexist: the latter is consumed before any other NAND operation. */
static unsigned char boot_buffer[SPL_BYTES];
#else
#define PAGE_BYTES 2048u
#define MIB (1024u * 1024u)
#endif
#define WRITE_ATTEMPTS 3

struct target {
    unsigned index, size;
    const char *name;
};

static const struct target targets[] = {
    [PART_MAIN]     = {2, 128 * MIB, "rootfs"},
    [PART_RECOVERY] = {4,  25 * MIB, "rootfs2"},
    [PART_OTA]      = {5,       MIB, "ota"},
#ifdef SDCR_BUILD
    [PART_RECOVERY_KERNEL] = {3, 8 * MIB, "kernel2"},
#endif
};

struct nand {
    int raw, view, view_checked;
    FILE *log;
    enum partition part;
    unsigned total, count;
    uint16_t good[];
};

/* The DISC's mtdblock_bbt_ro exposes 4 KiB sectors. Both buffers are
 * destinations of direct I/O, including the last partial image block. */
_Alignas(4096) static unsigned char source[BLOCK_SIZE_BYTES];
_Alignas(4096) static unsigned char readback[BLOCK_SIZE_BYTES];

#ifndef SDCR_BUILD
/* Require exactly one match, by both index and quoted name. */
static int partition_matches(const struct target *t) {
    FILE *f = fopen("/proc/mtd", "re");
    if (!f) return 0;
    char line[160], name[64];
    int found = 0;
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "dev:", 4)) continue;
        unsigned index, size, erase;
        int end = 0;
        if (sscanf(line, "mtd%3u: %8x %8x \"%63[^\"]\"%n",
                   &index, &size, &erase, name, &end) != 4 || !end || strcmp(line + end, "\n")) {
            found = 0;
            break;
        }
        if (index != t->index && strcmp(name, t->name)) continue;
        if (found || index != t->index || strcmp(name, t->name) ||
            size != t->size || erase != BLOCK_SIZE_BYTES) {
            found = 0;
            break;
        }
        found = 1;
    }
    if (ferror(f)) found = 0;
    return !fclose(f) && found;
}
#endif

/* A different block node would defeat O_EXCL's mounted-filesystem guard. */
static int view_matches(int fd, unsigned index) {
    struct stat st;
    if (fstat(fd, &st) || !S_ISBLK(st.st_mode)) return 0;
    char path[64], dev[32], expected[32];
    snprintf(path, sizeof path, "/sys/block/mtdblock_bbt_ro%u/dev", index);
    FILE *f = fopen(path, "re");
    if (!f) return 0;
    snprintf(expected, sizeof expected, "%u:%u\n", major(st.st_rdev), minor(st.st_rdev));
    int match = fgets(dev, sizeof dev, f) && !strcmp(dev, expected);
    return !fclose(f) && match;
}

static unsigned raw_spare(int fd, const struct target *t) {
    struct stat st;
    struct mtd_info_user info;
    if (fstat(fd, &st) || !S_ISCHR(st.st_mode) ||
        st.st_rdev != makedev(MTD_CHAR_MAJOR, 2 * t->index) ||
        ioctl(fd, MEMGETINFO, &info) || info.type != MTD_NANDFLASH ||
        !(info.flags & MTD_WRITEABLE) || info.size != t->size ||
        info.writesize != PAGE_BYTES || info.erasesize != BLOCK_SIZE_BYTES) return 0;
    return info.oobsize;
}

static int bad_block(const struct nand *n, off_t offset) {
    loff_t pos = offset;
    return ioctl(n->raw, MEMGETBADBLOCK, &pos);
}

/* Never update the mapping after open, even when a write fails. A new
 * marker would shift the bootloader's interpretation of subsequent data. */
static const char *scan_map(struct nand *n, int initial) {
    unsigned i = 0;
    for (unsigned block = 0; block < n->total; ++block) {
        int bad = bad_block(n, block * BLOCK_SIZE_BYTES);
        if (bad < 0) return "Cannot check NAND bad blocks";
        if (bad) continue;
        if (initial) n->good[i] = block;
        else if (i >= n->count || n->good[i] != block) return "NAND block map changed";
        ++i;
    }
    if (!initial && i != n->count) return "NAND block map changed";
    if (!i) return n->part == PART_OTA ? "Bad OTA flag block" : "No usable NAND blocks";
    if (initial) n->count = i;
    return NULL;
}

void nand_close(struct nand *n) {
    if (!n) return;
    if (n->raw >= 0) close(n->raw);
    if (n->view >= 0) close(n->view);
    free(n);
}

enum access_mode { NAND_WRITE, NAND_READ, NAND_PROBE, NAND_EXPORT };

static const char *open_target(struct nand **out, enum partition part, enum access_mode mode, FILE *log) {
    *out = NULL;
    if ((unsigned)part >= sizeof targets / sizeof targets[0]) return "Invalid NAND target";
    const struct target *t = &targets[part];
#ifdef SDCR_BUILD
    if (!layout_matches()) return "Unexpected NAND partitions";
#else
    if (!partition_matches(t)) return "Unexpected NAND partitions";
#endif
    /* OTA is a physical address, not a stream of good blocks. */
    unsigned total = part == PART_OTA ? 1 : t->size / BLOCK_SIZE_BYTES;
    struct nand *n = malloc(sizeof *n + total * sizeof n->good[0]);
    if (!n) return "Out of memory";
    *n = (struct nand){.raw = -1, .view = -1, .part = part, .total = total, .log = log};
    char path[64];
    const char *err = "Boot view busy or unavailable";
    if (mode != NAND_PROBE && part != PART_OTA) {
        snprintf(path, sizeof path, "/dev/mtdblock_bbt_ro%u", t->index);
        /* The 4.4 blktrans ioctl returns success for BLKFLSBUF without
         * invalidating cached pages. Raw mtd writes do not update them.
         * Bypass the cache for both backup and readback, retaining O_EXCL. */
        n->view = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_EXCL | O_DIRECT);
        if (n->view < 0) {
            if (errno == EINVAL) err = "Direct NAND read unavailable";
            if (log) fprintf(log, "Open %s: boot_io=direct errno=%d\n", path, errno);
            goto fail;
        }
        if (!view_matches(n->view, t->index)) goto fail;
        err = "Cannot flush NAND boot view";
        if (ioctl(n->view, BLKFLSBUF, 0)) goto fail;
    }
    snprintf(path, sizeof path, "/dev/mtd%u", t->index);
    n->raw = open(path, (mode == NAND_WRITE ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW);
    err = "Wrong or inaccessible NAND device";
    unsigned spare = n->raw < 0 ? 0 : raw_spare(n->raw, t);
    if (!spare) goto fail;
#ifdef SDCR_BUILD
    /* Only the physical backup path can inspect an unreviewed chip. The
     * running MainOS preflights its target separately from the SDCR pair. */
    if (mode != NAND_EXPORT) {
        struct disc_nand profile;
        err = disc_nand_probe(spare, (char *)boot_buffer, sizeof boot_buffer, &profile);
        if (!err) err = disc_kernel_check(&profile, part == PART_MAIN ? MAIN_NAND_IDS : RECOVERY_NAND_IDS);
        if (err) {
            if (log) fprintf(log, "NAND mtd%u: %s\n", t->index, err);
            goto fail;
        }
    }
#else
    if (spare != 64 && spare != 128) goto fail;
#endif
    struct mtd_ecc_stats stats;
    err = "Cannot check NAND ECC";
    if (ioctl(n->raw, ECCGETSTATS, &stats)) goto fail;
    err = scan_map(n, 1);
    if (err) goto fail;
    *out = n;
    return NULL;
fail:
    nand_close(n);
    return err;
}

const char *nand_open(struct nand **out, enum partition part, FILE *log) {
    return open_target(out, part, NAND_WRITE, log);
}

#ifdef SDCR_BUILD
const char *nand_open_readonly(struct nand **out, enum partition part, FILE *log) {
    return open_target(out, part, NAND_READ, log);
}

/* Use the physical flag only to rule out a pending Recovery boot. Neither
 * it nor mtd0 is opened for writing, even if the driver permits writes. */
const char *nand_read_spl(unsigned char **bytes, FILE *log) {
    struct nand *ota;
    const char *err = open_target(&ota, PART_OTA, NAND_EXPORT, log);
    if (err) return err;
    err = nand_require_main(ota);
    if (!err) {
        int fd = open("/dev/mtd0", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        unsigned spare;
        err = fd < 0 ? "Cannot open boot device" : boot_node(fd, &spare);
        if (!err) err = read_physical_boot(fd, boot_buffer);
        if (fd >= 0 && close(fd) && !err) err = "Cannot close boot device";
    }
    if (!err) err = nand_require_main(ota);
    nand_close(ota);
    if (!err) *bytes = boot_buffer;
    return err;
}
#endif

const char *nand_fits(struct nand *n, uint64_t size) {
    if (n->part == PART_OTA || !size) return "Invalid NAND image target or size";
    if (size > (uint64_t)n->count * BLOCK_SIZE_BYTES) return "Not enough good NAND blocks";
    return NULL;
}

const char *nand_preflight_main(uint64_t size) {
    struct nand *n;
    const char *err = open_target(&n, PART_MAIN, NAND_PROBE, NULL);
    if (err) return err;
    err = nand_fits(n, size);
    nand_close(n);
    return err;
}

static const char uncorrectable[] = "Uncorrectable NAND read";

/* Raw access follows our checked good-block map; a boot read always
 * addresses the independent logical stream exposed by the kernel. */
static const char *checked_read(struct nand *n, int fd, unsigned i, unsigned char *buf,
                                size_t len, const char *stage, unsigned *corrected) {
    off_t pos = (fd == n->view ? i : n->good[i]) * BLOCK_SIZE_BYTES;
    struct mtd_ecc_stats before, after;
    const char *err = "Cannot check NAND ECC";
    ssize_t got = -1;
    unsigned fixes = 0, failures = 0;
    int error = 0;
    if (ioctl(n->raw, ECCGETSTATS, &before)) {
        error = errno;
    } else {
        do got = pread(fd, buf, len, pos); while (got < 0 && errno == EINTR);
        if (got < 0) error = errno;
        if (ioctl(n->raw, ECCGETSTATS, &after)) {
            if (!error) error = errno;
        } else {
            fixes = after.corrected - before.corrected;
            failures = after.failed - before.failed;
            /* Even a full read can include an uncorrectable page. */
            if (got != (ssize_t)len) err = "Incomplete NAND read";
            else if (failures) err = uncorrectable;
            else err = NULL;
        }
    }
    if (n->log && (err || fixes))
        fprintf(n->log, "Read mtd%u: stage=%s via=%s logical=%u physical=%u got=%zd errno=%d "
                "ecc_corrected=%u ecc_failed=%u result=%s\n", targets[n->part].index,
                stage, fd == n->view ? "boot" : "raw", i, n->good[i], got, error,
                fixes, failures, err ? err : "corrected");
    if (corrected) *corrected = fixes;
    if (!err && fd == n->view) n->view_checked = 1;
    return err;
}

struct flash_run {
    const char *(*begin)(void *);
    void *context;
    unsigned erase_attempts, retries;
};

static const char *program(struct nand *n, unsigned i, size_t len, int attempts,
                           struct flash_run *run) {
    off_t pos = n->good[i] * BLOCK_SIZE_BYTES;
    FILE *log = n->log;
    unsigned corrected;
    const char *err = checked_read(n, n->raw, i, readback, len, "compare", &corrected);
    if (err) return err;
    if (!corrected && !memcmp(readback, source, len)) return NULL;

    struct erase_info_user erase = {.start = (uint32_t)pos, .length = BLOCK_SIZE_BYTES};
    for (int attempt = 0; attempt < attempts; ++attempt) {
        if (bad_block(n, pos)) return "Cannot confirm good NAND block";
        if (run && run->begin) {
            err = run->begin(run->context);
            if (err) return err;
            run->begin = NULL;
        }
        if (run) {
            ++run->erase_attempts;
            if (attempt) ++run->retries;
        }
        if (ioctl(n->raw, MEMERASE, &erase)) {
            if (log) fprintf(log, "Erase mtd%u: logical=%u physical=%u attempt=%d errno=%d\n",
                             targets[n->part].index, i, n->good[i], attempt + 1, errno);
            continue;
        }
        if (bad_block(n, pos)) return "NAND block failed after erase";
        /* A short program must start over with an erase, never resume in
         * the middle of a page or advance to a different block. */
        ssize_t written = pwrite(n->raw, source, len, pos);
        if (written != (ssize_t)len) {
            if (log) fprintf(log, "Write mtd%u: logical=%u physical=%u attempt=%d bytes=%zd errno=%d\n",
                             targets[n->part].index, i, n->good[i], attempt + 1, written,
                             written < 0 ? errno : 0);
            continue;
        }
        err = checked_read(n, n->raw, i, readback, len, "program", &corrected);
        /* Only retry a failed ECC check on a block we just programmed.
         * Never turn an unreadable initial comparison into an erase. */
        if (err == uncorrectable && attempt + 1 < attempts) continue;
        if (err) return err;
        if (!memcmp(readback, source, len)) return NULL;
        if (log) fprintf(log, "Program mismatch mtd%u: logical=%u physical=%u attempt=%d ecc_corrected=%u\n",
                         targets[n->part].index, i, n->good[i], attempt + 1, corrected);
    }
    return "NAND program or verify failed";
}

const char *nand_main_size(struct nand *n, uint32_t *size) {
    if (n->part != PART_MAIN || n->view < 0) return "Not offline MainOS";
    const char *err = checked_read(n, n->raw, 0, source, BLOCK_SIZE_BYTES, "header", NULL);
    if (err) return err;
    return image_main_span(source, n->count * BLOCK_SIZE_BYTES, size);
}

/* Both passes use the same physical mapping. A digest can identify an
 * existing backup without writing a second copy to the card. */
static const char *read_backup(struct nand *n, uint64_t size, hash_ctx *hash, int out_fd) {
    const char *err = nand_fits(n, size);
    if (!err) err = scan_map(n, 0);
    if (err) return err;
    if (ioctl(n->view, BLKFLSBUF, 0)) return "Cannot flush NAND boot view";
    const char *stage = hash ? "backup-digest" : "backup-copy";
    if (n->log) fprintf(n->log, "Backup mtd%u: stage=%s bytes=%llu boot_io=direct\n",
                        targets[n->part].index, stage, (unsigned long long)size);
    for (unsigned i = 0; size; ++i) {
        err = checked_read(n, n->view, i, source, BLOCK_SIZE_BYTES, stage, NULL);
        if (!err) err = checked_read(n, n->raw, i, readback, BLOCK_SIZE_BYTES, stage, NULL);
        if (err) return err;
        if (memcmp(source, readback, BLOCK_SIZE_BYTES)) {
            if (n->log) fprintf(n->log, "Backup mismatch mtd%u: stage=%s logical=%u physical=%u\n",
                                targets[n->part].index, stage, i, n->good[i]);
            return "NAND backup view mismatch";
        }
        size_t len = size < BLOCK_SIZE_BYTES ? (size_t)size : BLOCK_SIZE_BYTES;
        size -= len;
        if (hash) {
            if (hash_update(hash, source, len)) return "Cannot hash recovery";
            continue;
        }
        size_t written = 0;
        while (written < len) {
            ssize_t r = write(out_fd, source + written, len - written);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) return "Cannot write NAND backup";
            written += (size_t)r;
        }
    }
    return scan_map(n, 0);
}

const char *nand_backup_digest(struct nand *n, uint64_t size, unsigned char digest[SHA_LEN]) {
    hash_ctx *hash = hash_begin();
    if (!hash) return "Cannot hash recovery";
    const char *err = read_backup(n, size, hash, -1);
    if (hash_end(hash, err ? NULL : digest) && !err) return "Cannot hash recovery";
    return err;
}

const char *nand_backup(struct nand *n, int out_fd, uint64_t size) {
    return read_backup(n, size, NULL, out_fd);
}

static void sync_log(FILE *log) {
    fflush(log);
    int fd = fileno(log);
    if (fd >= 0) fsync(fd);
}

/* Diagnose the first disagreement using the original boot read, not a
 * second attempt. A fresh raw read is evidence only, never a substitute. */
static void log_mismatch(struct nand *n, const struct image *img, unsigned i,
                         size_t len, const unsigned char boot[SHA_LEN], unsigned corrected) {
    FILE *log = n->log;
    char expected[65], actual[65], raw[65];
    sha_text(img->blocks[i], expected);
    sha_text(boot, actual);
    fprintf(log, "Mismatch mtd%u: logical=%u physical=%u length=%zu boot_ecc_corrected=%u "
            "expected_sha256=%s boot_sha256=%s\n",
            targets[n->part].index, i, n->good[i], len, corrected, expected, actual);
    sync_log(log);
    unsigned raw_corrected;
    if (checked_read(n, n->raw, i, source, BLOCK_SIZE_BYTES, "diagnostic", &raw_corrected)) return;
    unsigned char digest[SHA_LEN];
    if (hash_block(source, len, digest)) {
        fprintf(log, "Cannot hash diagnostic raw read\n");
        return;
    }
    sha_text(digest, raw);
    fprintf(log, "Diagnostic mtd%u: logical=%u physical=%u raw_sha256=%s raw_matches=%s "
            "raw_ecc_corrected=%u\n", targets[n->part].index, i, n->good[i], raw,
            !memcmp(digest, img->blocks[i], SHA_LEN) ? "source" :
            !memcmp(digest, boot, SHA_LEN) ? "boot" : "neither", raw_corrected);
}

static const char *verify_view(struct nand *n, const struct image *img, unsigned *blocks_read) {
    FILE *log = n->log;
    if (ioctl(n->view, BLKFLSBUF, 0)) return "Cannot flush NAND boot view";
    hash_ctx *ctx = hash_begin();
    if (!ctx) return "Cannot start readback hash";
    uint64_t left = img->size;
    unsigned mismatches = 0, corrected = 0;
    unsigned char sha[SHA_LEN];
    for (unsigned i = 0; left; ++i) {
        unsigned fixes;
        const char *err = checked_read(n, n->view, i, readback, BLOCK_SIZE_BYTES, "verify", &fixes);
        size_t len = left < BLOCK_SIZE_BYTES ? (size_t)left : BLOCK_SIZE_BYTES;
        if (err || hash_update(ctx, readback, len) || hash_block(readback, len, sha)) {
            hash_end(ctx, NULL);
            return err ? err : "Cannot hash NAND readback";
        }
        if (memcmp(sha, img->blocks[i], SHA_LEN)) {
            if (log && !mismatches) log_mismatch(n, img, i, len, sha, fixes);
            ++mismatches;
        }
        corrected += fixes;
        ++*blocks_read;
        left -= len;
    }
    if (hash_end(ctx, sha)) return "Cannot hash NAND readback";
    if (log) {
        char actual[65];
        sha_text(sha, actual);
        fprintf(log, "Verify mtd%u: boot_sha256=%s mismatched_blocks=%u ecc_corrected=%u\n",
                targets[n->part].index, actual, mismatches, corrected);
    }
    if (mismatches || memcmp(sha, img->sha, SHA_LEN)) return "NAND boot view SHA mismatch";
    return scan_map(n, 0);
}

const char *nand_flash(struct nand *n, const struct image *img,
                       const char *(*before_erase)(void *), void *context) {
    FILE *log = n->log;
    struct flash_run run = {.begin = before_erase, .context = context};
    unsigned blocks = (unsigned)((img->size + BLOCK_SIZE_BYTES - 1) / BLOCK_SIZE_BYTES);
    unsigned verified = 0, rewritten = 0, boot_read = 0;
    if (log) {
        char expected[65];
        sha_text(img->sha, expected);
        fprintf(log, "Flash mtd%u: bytes=%llu expected_sha256=%s boot_io=direct "
                "good_blocks=%u total_blocks=%u\n", targets[n->part].index,
                (unsigned long long)img->size, expected, n->count, n->total);
        sync_log(log);
    }
    const char *err = nand_fits(n, img->size);
    if (!err && n->part == PART_MAIN && !before_erase) err = "Missing MainOS checkpoint";
    if (!err) err = scan_map(n, 0);
    /* A backup normally proves the direct read path. Reinstalls, restores
     * and post-erase retries can skip backup, so probe before erasing. */
    if (!err && !n->view_checked)
        err = checked_read(n, n->view, 0, readback, BLOCK_SIZE_BYTES, "preflight", NULL);
    while (!err && verified < blocks) {
        err = image_read_block(img, verified, source);
        if (err) break;
        off_t pos = n->good[verified] * BLOCK_SIZE_BYTES;
        unsigned before = run.erase_attempts;
        err = program(n, verified, BLOCK_SIZE_BYTES, WRITE_ATTEMPTS, &run);
        if (err) break;
        if (bad_block(n, pos)) {
            err = "NAND block changed during write";
            break;
        }
        if (run.erase_attempts != before) ++rewritten;
        ++verified;
    }
    if (err && log && verified < blocks && verified < n->count)
        fprintf(log, "Stopped mtd%u: logical=%u physical=%u error=%s\n",
                targets[n->part].index, verified, n->good[verified], err);
    if (!err) {
        if (log) fprintf(log, "Raw mtd%u: verified=%u rewritten=%u skipped=%u; checking boot view\n",
                         targets[n->part].index, verified, rewritten, verified - rewritten);
        err = verify_view(n, img, &boot_read);
    }
    if (log) {
        fprintf(log, "NAND mtd%u: blocks=%u rewritten=%u skipped=%u raw_verified=%u "
                "boot_read=%u erase_attempts=%u retries=%u bad_blocks=%u result=%s\n",
                targets[n->part].index, blocks, rewritten, verified - rewritten, verified,
                boot_read, run.erase_attempts, run.retries, n->total - n->count,
                err ? err : "verified");
        sync_log(log);
    }
    return err;
}

#ifdef SDCR_BUILD
const char *nand_require_main(struct nand *ota) {
    if (ota->part != PART_OTA) return "Not an OTA flag partition";
    const char *err = scan_map(ota, 0);
    if (!err) err = checked_read(ota, ota->raw, 0, readback, PAGE_BYTES, "selector", NULL);
    if (!err) err = require_main_boot(readback, ota->log);
    return err ? err : scan_map(ota, 0);
}
#endif

const char *nand_flag(struct nand *n, int recovery) {
    if (n->part != PART_OTA) return "Not an OTA flag partition";
    const char *err = scan_map(n, 0);
    if (err) return err;
    const char *flag = recovery ? "ota:kernel2" : "ota:kernel";
    memset(source, ' ', 256);
    memcpy(source, flag, strlen(flag));
    memset(source + 256, 0xff, PAGE_BYTES - 256);
    err = program(n, 0, PAGE_BYTES, 1, NULL);
    return err ? err : scan_map(n, 0);
}
