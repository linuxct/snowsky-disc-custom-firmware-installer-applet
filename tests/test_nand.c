#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/major.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>
#include <mtd/mtd-user.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#include <unistd.h>
#include "../src/image.h"
#include "../src/nand.h"
#define CARD "card"
#define STATE_DIR "data"
#include "../src/session.h"

#ifdef SDCR_BUILD
#include <sys/klog.h>
static int sim_klogctl(int, char *, int);
#define klogctl sim_klogctl
/* Give the two target kernels independently selectable coverage. */
#undef RECOVERY_NAND_IDS
#undef MAIN_NAND_IDS
static const char *recovery_ids = "0b12,0bf2", *main_ids = "0b12,0bf2";
#define RECOVERY_NAND_IDS recovery_ids
#define MAIN_NAND_IDS main_ids
#endif

/* Substitute only the device/file boundary. No path in the NAND implementation
 * reaches a host device, even when the tests run as root. */
static FILE *sim_fopen(const char *, const char *);
static int sim_open(const char *, int);
static int sim_close(int);
static int sim_fstat(int, struct stat *);
static int sim_ioctl(int, unsigned long, void *);
static ssize_t sim_pread(int, void *, size_t, off_t);
static ssize_t sim_pwrite(int, const void *, size_t, off_t);
static ssize_t sim_write(int, const void *, size_t);
#define fopen sim_fopen
#define open sim_open
#define close sim_close
#define fstat sim_fstat
#define ioctl sim_ioctl
#define pread sim_pread
#define pwrite sim_pwrite
#define write sim_write
#include "../src/nand.c"
#undef fopen
#undef open
#undef close
#undef fstat
#undef ioctl
#undef pread
#undef pwrite
#undef write
#undef klogctl

#define B BLOCK_SIZE_BYTES
#define IMAGE_BYTES (2 * B + 17)
#define TABLE "dev:    size   erasesize  name\n" \
              "mtd0: 00200000 00020000 \"uboot\"\n" \
              "mtd1: 00800000 00020000 \"kernel\"\n" \
              "mtd2: 08000000 00020000 \"rootfs\"\n" \
              "mtd3: 00800000 00020000 \"kernel2\"\n" \
              "mtd4: 01900000 00020000 \"rootfs2\"\n" \
              "mtd5: 00100000 00020000 \"ota\"\n" \
              "mtd6: 00100000 00020000 \"mac\"\n" \
              "mtd7: 05300000 00020000 \"userdata\"\n"

/* Full-size bad-block tables; only the first few blocks need backing data. */
enum fault {
    OK, MOUNTED, WRONG_RAW, WRONG_VIEW, NO_WRITE, NOT_NAND, WRONG_SIZE, WRONG_PAGE,
    WRONG_ERASE, NO_INFO, NO_MAP, NO_STATS, FLUSH_ERROR, SHORT_READ, CORRECTED,
    FAILED_READ, FAILED_VERIFY, VERIFY_ECC_ONCE, LOST_STATS, BAD_ON_ERASE, BAD_ON_READBACK,
    ERASE_ERROR, SHORT_ONCE, SHORT_PROGRAM, CORRUPT_PROGRAM, LOGICAL_SWAP,
    LOGICAL_DAMAGE, DAMAGE_AFTER_WRITE, LOGICAL_SHORT, LOGICAL_ECC, MAP_CHANGED, OUTPUT_FULL,
    MEDIA_DAMAGE, DIAGNOSTIC_ECC, DIRECT_UNAVAILABLE, WRONG_KERNEL_OFFSET, POWER_AFTER_ROOT,
    BOOT_BAD, BOOT_MARKER, BOOT_SHORT, BOOT_CORRECTED, BOOT_FAILED, BOOT_NODE, BOOT_SIZE,
    BOOT_STATS, BOOT_OOB_ERROR, BOOT_INITIAL_ECC, OTA_DURING_READ
};

static struct disk {
    unsigned char bad[MAX_BLOCKS], data[7][B];
    unsigned erases[7], programs[7], logical_reads, flushes;
    int raw_open, view_open, direct, cached, writable;
    unsigned char first_page[4096];
    struct mtd_ecc_stats ecc;
} root, ota, kernel;
static enum fault fault;
static unsigned affected;
static unsigned spare_bytes = 64;
static int fault_kernel;

#ifdef SDCR_BUILD
#define PROBE_LINE(m, d) "<6>[ 0.1] " DISC_PROBE_PREFIX " = 0x" m ", id_device = 0x" d "\n"
static const char *probe_log, *strength;
static int exporting, boot_fd;
static unsigned boot_opens, boot_reads, markers, probe_calls;

static int sim_klogctl(int op, char *buf, int size) {
    assert(op == 3 && !exporting);
    ++probe_calls;
    const char *line = probe_log ? probe_log :
        spare_bytes == 128 ? PROBE_LINE("0b", "12") : PROBE_LINE("0b", "f2");
    if (!*line) return -1;
    assert((size_t)size > strlen(line));
    memcpy(buf, line, strlen(line));
    return strlen(line);
}

static int boot_ioctl(unsigned long op, void *arg) {
    assert(exporting && boot_fd);
    switch (op) {
    case MEMGETINFO:
        *(struct mtd_info_user *)arg = (struct mtd_info_user){
            .type = MTD_NANDFLASH, .flags = MTD_CAP_NANDFLASH,
            .size = fault == BOOT_SIZE ? B : SPL_BYTES, .writesize = PAGE_BYTES,
            .erasesize = B, .oobsize = spare_bytes
        };
        return 0;
    case MEMGETBADBLOCK:
        assert(*(off_t *)arg == (off_t)boot_reads * B);
        return fault == BOOT_BAD && boot_reads == 15;
    case MEMREADOOB64: {
        struct mtd_oob_buf64 *oob = arg;
        assert(oob->start == boot_reads * B + (markers % 2) * PAGE_BYTES && oob->length == 1);
        ++markers;
        if (fault == BOOT_OOB_ERROR) return -1;
        *(unsigned char *)(uintptr_t)oob->usr_ptr = fault == BOOT_MARKER && markers == 32 ? 0 : 0xff;
        return 0;
    }
    case ECCGETSTATS:
        *(struct mtd_ecc_stats *)arg = (struct mtd_ecc_stats){
            .corrected = fault == BOOT_INITIAL_ECC || (boot_reads && fault == BOOT_CORRECTED),
            .failed = boot_reads && fault == BOOT_FAILED
        };
        return fault == BOOT_STATS ? -1 : 0;
    default: abort();
    }
}
#endif

static struct disk *disk_for(int fd) {
    if (fd == 3 || fd == 13) return &kernel;
    return fd == 5 ? &ota : &root;
}

static int inject(struct disk *d, unsigned block) {
    return block == affected && (d == &kernel) == fault_kernel;
}
static int probe;
static unsigned main_opens;
static void check_erase_record(void);
static const char *table;
static unsigned char input[IMAGE_BYTES], output[IMAGE_BYTES];
static size_t output_size;
static struct image img;

static void reset(void) {
    assert(!root.raw_open && !ota.raw_open && !root.view_open && !kernel.raw_open && !kernel.view_open);
    memset(&root, 0, sizeof root);
    memset(&ota, 0, sizeof ota);
    memset(&kernel, 0, sizeof kernel);
    fault_kernel = 0;
#ifdef SDCR_BUILD
    assert(!boot_fd && !exporting);
    memcpy(ota.data[0], "ota:kernel ", 11);
    probe_log = strength = NULL;
    boot_opens = probe_calls = 0;
#endif
    fault = OK;
    affected = 1;
    table = TABLE;
    main_opens = 0;
    output_size = 0;
}

static FILE *sim_fopen(const char *path, const char *mode) {
    assert(mode[0] == 'r');
    const char *text;
    if (!strcmp(path, "/proc/mtd")) text = table;
#ifdef SDCR_BUILD
    else if (!strcmp(path, "/sys/class/mtd/mtd0/ecc_strength"))
        text = strength ? strength : spare_bytes == 128 ? "7\n" : "3\n";
    else if (!strcmp(path, "/sys/class/mtd/mtd0/offset")) text = "0\n";
    else if (!strcmp(path, "/sys/class/mtd/mtd1/offset")) text = "2097152\n";
    else if (!strcmp(path, "/sys/class/mtd/mtd6/offset")) text = "180355072\n";
    else if (!strcmp(path, "/sys/class/mtd/mtd7/offset")) text = "181403648\n";
#endif
    else if (!strcmp(path, "/sys/block/mtdblock_bbt_ro2/dev")) text = "240:2\n";
    else if (!strcmp(path, "/sys/block/mtdblock_bbt_ro3/dev")) text = "240:3\n";
    else if (!strcmp(path, "/sys/class/mtd/mtd2/offset")) text = "10485760\n";
    else if (!strcmp(path, "/sys/class/mtd/mtd3/offset"))
        text = fault == WRONG_KERNEL_OFFSET ? "2097152\n" : "144703488\n";
    else if (!strcmp(path, "/sys/class/mtd/mtd4/offset")) text = "153092096\n";
    else if (!strcmp(path, "/sys/class/mtd/mtd5/offset")) text = "179306496\n";
    else if (!strcmp(path, "/sys/block/mtdblock_bbt_ro4/dev")) text = "240:4\n";
    else abort();
    return fmemopen((void *)text, strlen(text), "r");
}

/* Raw handles use the MTD index; boot-view handles use index + 10. */
static int sim_open(const char *path, int flags) {
#ifdef SDCR_BUILD
    if (exporting) {
        assert((flags & O_ACCMODE) == O_RDONLY && (flags & O_NOFOLLOW) && (flags & O_CLOEXEC));
        if (!strcmp(path, "/dev/mtd0")) {
            assert(!boot_fd && ota.raw_open && !ota.writable);
            ++boot_opens;
            boot_reads = markers = 0;
            return boot_fd = 90;
        }
        assert(!strcmp(path, "/dev/mtd5"));
    }
#endif
    unsigned i;
    if (sscanf(path, "/dev/mtdblock_bbt_ro%u", &i) == 1) {
        struct disk *d = disk_for(i);
        assert(!probe && i >= 2 && i <= 4 && !d->view_open);
        assert((flags & O_EXCL) && (flags & O_ACCMODE) == O_RDONLY);
        if (fault == MOUNTED) return -1;
        d->direct = flags & O_DIRECT;
        return d->view_open = 10 + i;
    }
    assert(sscanf(path, "/dev/mtd%u", &i) == 1 && i >= 2 && i <= 5);
    if (i == 2) ++main_opens;
    if (probe || (i == 2 && !root.view_open)) assert((flags & O_ACCMODE) == O_RDONLY);
#ifndef SDCR_BUILD
    else assert((flags & O_ACCMODE) == O_RDWR);
#endif
    struct disk *d = disk_for(i);
    d->writable = (flags & O_ACCMODE) == O_RDWR;
    assert(!d->raw_open);
    return d->raw_open = i;
}

static int sim_close(int fd) {
#ifdef SDCR_BUILD
    if (fd == boot_fd) { boot_fd = 0; return 0; }
#endif
    struct disk *d = disk_for(fd);
    if (fd == d->view_open) d->view_open = d->cached = 0;
    else if (fd == d->raw_open) d->raw_open = 0;
    else abort();
    return 0;
}

static int sim_fstat(int fd, struct stat *st) {
#ifdef SDCR_BUILD
    if (fd == boot_fd) {
        st->st_mode = S_IFCHR;
        st->st_rdev = makedev(90, fault == BOOT_NODE ? 2 : 0);
        return 0;
    }
#endif
    if (fd == disk_for(fd)->view_open) {
        st->st_mode = S_IFBLK;
        st->st_rdev = makedev(240, fault == WRONG_VIEW ? 0 : fd - 10);
    } else {
        st->st_mode = S_IFCHR;
        st->st_rdev = makedev(90, fault == WRONG_RAW ? 0 : 2 * fd);
    }
    return 0;
}

static int sim_ioctl(int fd, unsigned long op, void *arg) {
#ifdef SDCR_BUILD
    if (fd == boot_fd) return boot_ioctl(op, arg);
#endif
    struct disk *d = disk_for(fd);
    if (op == BLKFLSBUF) {
        assert(fd == d->view_open && !probe);
        ++d->flushes;
        return fault == FLUSH_ERROR ? -1 : 0;
    }
    assert(fd == d->raw_open);
    unsigned blocks = fd == 2 ? 1024 : fd == 3 ? 64 : fd == 4 ? 200 : 8;
    switch (op) {
    case MEMGETINFO:
        *(struct mtd_info_user *)arg = (struct mtd_info_user){
            .type = fault == NOT_NAND ? MTD_NORFLASH : MTD_NANDFLASH,
            .flags = fault == NO_WRITE ? 0 : MTD_WRITEABLE,
            .size = fault == WRONG_SIZE ? B : blocks * B,
            .writesize = fault == WRONG_PAGE ? 4096 : 2048,
            .oobsize = spare_bytes,
            .erasesize = fault == WRONG_ERASE ? B / 2 : B,
        };
        return fault == NO_INFO ? -1 : 0;
    case MEMGETBADBLOCK: {
        loff_t pos = *(loff_t *)arg;
        assert(pos >= 0 && pos % B == 0 && pos / B < blocks);
        return fault == NO_MAP ? -1 : d->bad[pos / B];
    }
    case ECCGETSTATS:
        if (fault == NO_STATS) return -1;
        *(struct mtd_ecc_stats *)arg = d->ecc;
        return 0;
    case MEMERASE: {
        struct erase_info_user *e = arg;
        unsigned b = e->start / B;
        assert(!probe && e->length == B && e->start % B == 0 && b < 7 && !d->bad[b]);
        assert(d->writable && (fd != 5 || b == 0));
        if (fd == 2) check_erase_record();
        ++d->erases[b];
        if (inject(d, b) && fault == ERASE_ERROR) return -1;
        memset(d->data[b], 0xff, B);
        if (inject(d, b) && fault == BAD_ON_ERASE) d->bad[b] = 1;
        return 0;
    }
    default: abort(); /* Includes any attempt to mark a block bad. */
    }
}

static ssize_t sim_pwrite(int fd, const void *buf, size_t len, off_t pos) {
    struct disk *d = disk_for(fd);
    unsigned b = pos / B;
    assert(!probe && fd == d->raw_open && b < 7 && pos % B == 0 && !d->bad[b]);
    assert(d->writable && (fd == 5 ? (len == 2048 && !b) : len == B));
    assert(++d->programs[b] <= d->erases[b]);
    if (inject(d, b) && (fault == SHORT_PROGRAM || fault == SHORT_ONCE)) {
        len /= 2;
        if (fault == SHORT_ONCE) fault = OK;
    }
    memcpy(d->data[b], buf, len);
    if (inject(d, b) && fault == CORRUPT_PROGRAM) d->data[b][len / 2] ^= 1;
    return len;
}

static ssize_t sim_pread(int fd, void *buf, size_t len, off_t pos) {
#ifdef SDCR_BUILD
    if (fd == boot_fd) {
        assert(exporting && len == B && pos == (off_t)boot_reads * B);
        assert(markers == (boot_reads + 1) * 2);
        memset(buf, 0x40 + boot_reads++, len);
        if (fault == OTA_DURING_READ) memcpy(ota.data[0], "ota:kernel2", 11);
        return fault == BOOT_SHORT && boot_reads == 16 ? len - 1 : len;
    }
#endif
    struct disk *d = disk_for(fd);
    unsigned b = pos / B;
    assert(!probe && pos % B == 0 && len == (fd == 5 ? 2048 : B));
    if (fd == d->view_open) {
        ++d->logical_reads;
        if (d->direct && (fault == DIRECT_UNAVAILABLE || (uintptr_t)buf % 4096 ||
                          pos % 4096 || len % 4096)) {
            errno = EINVAL;
            return -1;
        }
        if (inject(d, b)) {
            if (fault == LOGICAL_SWAP) ++b;
            if (fault == LOGICAL_SHORT) return 0;
            if (fault == LOGICAL_ECC) ++d->ecc.failed;
            if (fault == MAP_CHANGED) d->bad[fd == 13 ? 63 : fd == 14 ? 199 : MAX_BLOCKS - 1] = 1;
        }
        /* Independent boot mapping, not the writer's map. */
        for (unsigned p = 0; p <= b && p < 7; ++p) b += d->bad[p];
    } else {
        assert(fd == d->raw_open && b < 7 && !d->bad[b]);
        if (inject(d, b)) {
            if (fault == SHORT_READ) return len - 1;
            if (fault == CORRECTED) ++d->ecc.corrected;
            if (fault == FAILED_READ || (fault == FAILED_VERIFY && d->programs[b])) ++d->ecc.failed;
            if (fault == VERIFY_ECC_ONCE && d->programs[b]) {
                ++d->ecc.failed;
                fault = OK;
            }
            if (fault == LOST_STATS) fault = NO_STATS;
            if (fault == BAD_ON_READBACK && d->programs[b]) d->bad[b] = 1;
        }
    }
    assert(b < 7);
    if (fd == d->view_open && inject(d, pos / B) && fault == MEDIA_DAMAGE)
        d->data[b][0] ^= 1;
    memcpy(buf, d->data[b], len);
    /* DISC blktrans returns success on BLKFLSBUF without discarding the
     * cached page. A raw write changes only the underlying medium. */
    if (fd == d->view_open && !d->direct && !pos) {
        if (d->cached) memcpy(buf, d->first_page, sizeof d->first_page);
        else {
            memcpy(d->first_page, buf, sizeof d->first_page);
            d->cached = 1;
        }
    }
    if (fd == d->view_open && inject(d, pos / B) && fault == DIAGNOSTIC_ECC) {
        ((unsigned char *)buf)[0] ^= 1;
        fault = FAILED_READ;
    }
    if (fd == d->view_open && inject(d, pos / B) &&
        (fault == LOGICAL_DAMAGE || (fault == DAMAGE_AFTER_WRITE && d->programs[0])))
        ((unsigned char *)buf)[len / 2] ^= 1;
    return len;
}

static ssize_t sim_write(int fd, const void *buf, size_t len) {
    if (fd != 42) {
        if (fault == OUTPUT_FULL && lseek(fd, 0, SEEK_CUR) > 0) return -1;
        return write(fd, buf, len);
    }
    assert(output_size + len <= sizeof output);
    if (fault == OUTPUT_FULL && output_size) return -1;
    if (len > 8192) len = 8192;
    memcpy(output + output_size, buf, len);
    output_size += len;
    return len;
}

static void test_preflight(void) {
    struct nand *n;
    const enum fault errors[] = {MOUNTED, WRONG_RAW, WRONG_VIEW, NO_WRITE, NOT_NAND,
        WRONG_SIZE, WRONG_PAGE, WRONG_ERASE, NO_INFO, NO_MAP, NO_STATS, FLUSH_ERROR};
    for (unsigned i = 0; i < sizeof errors / sizeof *errors; ++i) {
        reset();
        fault = errors[i];
        assert(nand_open(&n, PART_MAIN, NULL) && !n);
    }
    reset();
    spare_bytes = 32;
    assert(nand_open(&n, PART_MAIN, NULL) && !n);
    assert(nand_open(&n, PART_RECOVERY, NULL) && !n);
    assert(nand_open(&n, PART_OTA, NULL) && !n);
#ifdef SDCR_BUILD
    assert(nand_open(&n, PART_RECOVERY_KERNEL, NULL) && !n);
#endif
    assert(!root.erases[0] && !kernel.erases[0] && !ota.erases[0]);
    spare_bytes = 64;
    table = "mtd2: 08000000 00020000 \"rootfs2\"\n";
    assert(nand_open(&n, PART_MAIN, NULL));
    table = "mtd3: 08000000 00020000 \"rootfs\"\n";
    assert(nand_open(&n, PART_MAIN, NULL));
    table = TABLE "mtd7: 08000000 00020000 \"rootfs\"\n";
    assert(nand_open(&n, PART_MAIN, NULL));
    reset();
    probe = 1;
    root.bad[1000] = 1;
    assert(!nand_preflight_main(1023 * B));
    assert(nand_preflight_main(1023 * B + 1));
    probe = 0;
    memset(root.bad + 2, 1, sizeof root.bad - 2);
    assert(!nand_open(&n, PART_RECOVERY, NULL));
    assert(!nand_fits(n, 2 * B) && nand_fits(n, 0) && nand_fits(n, UINT64_MAX));
    assert(nand_flash(n, &img, NULL, NULL) && !root.erases[0]);
    assert(nand_backup(n, 42, img.size) && !output_size);
    nand_close(n);
}

static void test_mapping(void) {
    reset();
    struct nand *n, *flag;
    root.bad[0] = root.bad[2] = root.bad[3] = 1;
    assert(!nand_open(&n, PART_RECOVERY, NULL));
    assert(!nand_open(&flag, PART_OTA, NULL));
    assert(!nand_flash(n, &img, NULL, NULL));
    assert(!memcmp(root.data[1], input, B) && !memcmp(root.data[4], input + B, B));
    assert(!memcmp(root.data[5], input + 2 * B, 17));
    for (unsigned i = 17; i < B; ++i) assert(root.data[5][i] == 0xff);
    assert(!root.erases[6] && !ota.erases[0]);
    assert(!nand_backup(n, 42, img.size) && output_size == img.size);
    assert(!memcmp(input, output, output_size));
    assert(!nand_flash(n, &img, NULL, NULL));
    assert(root.erases[1] == 1 && root.erases[4] == 1 && root.erases[5] == 1);
    fault = CORRECTED;
    assert(!nand_flash(n, &img, NULL, NULL) && root.erases[1] == 2);
    fault = OK;
    assert(!nand_flag(flag, 1));
    root.bad[3] = 0;
    assert(nand_flash(n, &img, NULL, NULL) && !root.erases[3]);
    nand_close(flag);
    nand_close(n);
}

static const char *checkpoint(void *arg) {
    unsigned *count = arg;
    if (!count) return "Checkpoint failed";
    ++*count;
    return NULL;
}

static void test_interruptions(int mutator) {
    struct nand *n;
    reset();
    assert(!nand_open(&n, PART_MAIN, NULL));
    unsigned starts = 0;
    assert(nand_flash(n, &img, NULL, NULL) && !root.erases[0]);
    assert(nand_flash(n, &img, checkpoint, NULL) && !root.erases[0]);
    unsigned char changed = input[B] ^ 1;
    assert(pwrite(mutator, &changed, 1, B) == 1);
    assert(nand_flash(n, &img, checkpoint, &starts) && root.programs[0] && !root.erases[1]);
    assert(starts == 1);
    assert(pwrite(mutator, input + B, 1, B) == 1);
    fault = SHORT_ONCE;
    assert(!nand_flash(n, &img, checkpoint, &starts) && starts == 2);
    assert(!nand_flash(n, &img, checkpoint, &starts) && starts == 2);
    assert(root.erases[0] == 1 && root.erases[1] == 2 && root.erases[2] == 1);
    nand_close(n);

    const enum fault faults[] = {SHORT_READ, FAILED_READ, FAILED_VERIFY, LOST_STATS,
        BAD_ON_ERASE, BAD_ON_READBACK, ERASE_ERROR, SHORT_PROGRAM, CORRUPT_PROGRAM};
    for (unsigned i = 0; i < sizeof faults / sizeof *faults; ++i) {
        reset();
        assert(!nand_open(&n, PART_MAIN, NULL));
        fault = faults[i];
        assert(nand_flash(n, &img, checkpoint, &starts) && root.programs[0] == 1 && !root.erases[2]);
        if (fault == FAILED_VERIFY) assert(root.programs[1] == 3);
        assert(root.erases[1] <= 3 && root.logical_reads == 1); /* Direct I/O preflight only. */
        if (fault == SHORT_READ || fault == FAILED_READ || fault == NO_STATS) assert(!root.erases[1]);
        if (fault == BAD_ON_ERASE) assert(!root.programs[1]);
        nand_close(n);
    }
}

static void test_verification(void) {
    unsigned starts = 0;
    const enum fault faults[] = {LOGICAL_SWAP, LOGICAL_DAMAGE, LOGICAL_SHORT, LOGICAL_ECC,
                                 MAP_CHANGED, FLUSH_ERROR};
    struct nand *n;
    for (unsigned i = 0; i < sizeof faults / sizeof *faults; ++i) {
        reset();
        assert(!nand_open(&n, PART_MAIN, NULL));
        fault = faults[i];
        assert(nand_flash(n, &img, checkpoint, &starts) && root.programs[2] == 1);
        root.bad[MAX_BLOCKS - 1] = 0;
        assert(nand_backup(n, 42, img.size));
        nand_close(n);
    }
    reset();
    assert(!nand_open(&n, PART_MAIN, NULL));
    root.bad[1] = 1;
    assert(nand_flash(n, &img, checkpoint, &starts) && !root.erases[0]);
    root.bad[1] = 0;
    img.sha[0] ^= 1;
    assert(nand_flash(n, &img, checkpoint, &starts) && root.logical_reads == 4);
    img.sha[0] ^= 1;
    fault = OUTPUT_FULL;
    assert(nand_backup(n, 42, img.size) && output_size < img.size);
    fault = FAILED_READ;
    output_size = 0;
    assert(nand_backup(n, 42, img.size) && output_size == B);
    nand_close(n);
}

static void test_backup_then_flash(enum partition part) {
    reset();
    unsigned starts = 0;
    struct nand *n;
    unsigned char sha[SHA_LEN], saved[SHA_LEN];
    root.bad[0] = 1;
    assert(!nand_open(&n, part, NULL));
    assert(!nand_backup_digest(n, img.size, sha));
    assert(!nand_backup(n, 42, img.size));
    assert(output_size == img.size && !hash_block(output, output_size, saved));
    assert(!memcmp(sha, saved, SHA_LEN) && memcmp(sha, img.sha, SHA_LEN));
    assert(!nand_flash(n, &img, checkpoint, &starts));
    assert(!memcmp(root.data[1], input, B) && starts == 1);
    nand_close(n);
    assert(!nand_open(&n, part, NULL));
    assert(!nand_flash(n, &img, checkpoint, &starts));
    assert(root.erases[1] == 1 && root.erases[2] == 1 && root.erases[3] == 1 && starts == 1);
    nand_close(n);

    reset();
    assert(!nand_open(&n, part, NULL));
    fault = DIRECT_UNAVAILABLE;
    assert(nand_flash(n, &img, checkpoint, &starts) && !root.erases[0] && starts == 1);
    nand_close(n);
}

static void test_mismatch_log(enum partition part, enum fault damage) {
    reset();
    struct nand *n;
    unsigned starts = 0;
    FILE *log = tmpfile();
    assert(log);
    /* The first bad block must not obscure the physical location. */
    if (damage != DIAGNOSTIC_ECC) root.bad[0] = 1;
    assert(!nand_open(&n, part, log));
    fault = damage;
    const char *err = nand_flash(n, &img, checkpoint, &starts);
    assert(err && !strcmp(err, "NAND boot view SHA mismatch"));
    assert(starts == 1 && !ota.erases[0]);
    nand_close(n);
    char text[2048], expected_block[65], actual_block[65], actual_image[65], full[65];
    unsigned char sha[SHA_LEN];
    memcpy(output, input, sizeof input);
    output[B + (damage == LOGICAL_DAMAGE ? B / 2 : 0)] ^= 1;
    sha_text(img.blocks[1], expected_block);
    sha_text(img.sha, full);
    assert(!hash_block(output + B, B, sha));
    sha_text(sha, actual_block);
    assert(!hash_block(output, sizeof input, sha));
    sha_text(sha, actual_image);
    rewind(log);
    size_t bytes = fread(text, 1, sizeof text - 1, log);
    text[bytes] = 0;
    assert(!fclose(log));
    assert(strstr(text, part == PART_MAIN ? "Mismatch mtd2:" : "Mismatch mtd4:"));
    assert(strstr(text, damage == DIAGNOSTIC_ECC ? "logical=1 physical=1" : "logical=1 physical=2"));
    assert(strstr(text, expected_block) && strstr(text, actual_block));
    assert(strstr(text, full) && strstr(text, actual_image));
    assert(strstr(text, "mismatched_blocks=1") && strstr(text, "result=NAND boot view SHA mismatch"));
    if (damage == DIAGNOSTIC_ECC) {
        assert(strstr(text, "stage=diagnostic via=raw") && strstr(text, "ecc_failed=1"));
        assert(!strstr(text, "raw_matches="));
    } else {
        assert(strstr(text, damage == MEDIA_DAMAGE ? "raw_matches=boot" : "raw_matches=source"));
        char raw[80];
        snprintf(raw, sizeof raw, "raw_sha256=%s", damage == MEDIA_DAMAGE ? actual_block : expected_block);
        assert(strstr(text, raw));
    }
}

static void test_flag(void) {
    reset();
    struct nand *n;
    ota.bad[0] = 1;
    assert(nand_open(&n, PART_OTA, NULL));
    ota.bad[0] = 0;
    ota.bad[1] = 1;
    assert(!nand_open(&n, PART_OTA, NULL));
    assert(nand_flash(n, &img, NULL, NULL) && nand_backup(n, 42, img.size));
    ota.bad[0] = 1;
    assert(nand_flag(n, 1) && !ota.erases[0]);
    ota.bad[0] = 0;
    assert(!nand_flag(n, 1) && !nand_flag(n, 1) && ota.erases[0] == 1);
    assert(!memcmp(ota.data[0], "ota:kernel2", 11));
    for (unsigned i = 11; i < B; ++i) assert(ota.data[0][i] == (i < 256 ? ' ' : 0xff));
    assert(!nand_flag(n, 0) && !memcmp(ota.data[0], "ota:kernel ", 11));
    affected = 0;
    fault = CORRUPT_PROGRAM;
    assert(nand_flag(n, 1));
    fault = FAILED_VERIFY;
    assert(nand_flag(n, 0));
    nand_close(n);
}

/* Exercise the complete two-boot handoff with real files and the NAND above.
 * Model the board's sysfs and kernel mounts, never open a host device. */

static const char *battery = "78\n";
static const char *cmdline = "init=/linuxrc root=/dev/mtdblock_bbt_ro2 ro\n";
static FILE *board_file(const char *path, const char *mode) {
    const char *s = !strcmp(path, "/proc/cmdline") ? cmdline : battery;
    if (s == battery && fault == POWER_AFTER_ROOT && root.programs[0]) s = "40\n";
    return s ? fmemopen((void *)s, strlen(s), mode) : NULL;
}

static int board_open(const char *path, int flags, ...) {
    if (!strcmp(path, "/dev/i2c-2")) return open("/dev/null", flags);
    assert(!strcmp(path, "/tmp/disc-install.lock"));
    return open("lock", flags, 0600);
}

static int address, soc, ready;
static int board_ioctl(int fd, unsigned long op, uintptr_t arg) {
    assert(fd >= 0);
    if (op == I2C_SLAVE || op == I2C_SLAVE_FORCE) {
        address = (int)arg;
        return 0;
    }
    assert(op == I2C_SMBUS);
    struct i2c_smbus_ioctl_data *req = (void *)arg;
    assert(req->read_write == I2C_SMBUS_READ && req->size == I2C_SMBUS_BYTE_DATA);
    if (address != 0x64) return -1; /* No USB. */
    switch (req->command) {
    case 0x00: req->data->byte = 0xa0; break;
    case 0x08: req->data->byte = 0; break;
    case 0xa7: req->data->byte = ready; break;
    case 0x04: req->data->byte = soc; break;
    default: abort();
    }
    return 0;
}

#define ioctl(fd, op, arg) board_ioctl(fd, op, (uintptr_t)(arg))
#define statfs(path, st) ((st)->f_type = UBIFS_SUPER_MAGIC, 0)
#define fopen board_file
#define open board_open
#include "../src/device.c"
#undef ioctl
#undef open
#undef fopen
#undef statfs

static char expected[65];
#undef STOCK_SIZE
#undef STOCK_SHA
#define STOCK_SIZE IMAGE_BYTES
#define STOCK_SHA expected

#ifdef SDCR_BUILD
/* Pin small but distinct kernel files independently of the simulated NAND. */
#undef PACKAGED_RECOVERY_SIZE
#undef PACKAGED_RECOVERY_SHA
#undef PACKAGED_KERNEL_SIZE
#undef PACKAGED_KERNEL_SHA
#undef STOCK_KERNEL_SHA
static uint64_t package_size;
static char package_sha[65], kernel_sha[65], stock_kernel_sha[65];
#define PACKAGED_RECOVERY_SIZE package_size
#define PACKAGED_RECOVERY_SHA package_sha
#define PACKAGED_KERNEL_SIZE IMAGE_BYTES
#define PACKAGED_KERNEL_SHA kernel_sha
#define STOCK_KERNEL_SHA stock_kernel_sha
#define CUSTOM_BYTE 0x5c

static void kernel_file(const char *path, int value, char sha[65]) {
    memset(output, value, sizeof output);
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0 && write(fd, output, sizeof output) == sizeof output && !close(fd));
    unsigned char hash[SHA_LEN];
    assert(!hash_block(output, sizeof output, hash));
    sha_text(hash, sha);
}

static void package_fixture(const struct image *recovery) {
    package_size = recovery->size;
    sha_text(recovery->sha, package_sha);
    kernel_file(RECOVERY_KERNEL_IMG, CUSTOM_BYTE, kernel_sha);
    unsigned char hash[SHA_LEN];
    memset(output, 0, sizeof output);
    assert(!hash_block(output, sizeof output, hash));
    sha_text(hash, stock_kernel_sha);
}
#endif

static const char *boot_error;
static unsigned boot_probes;
static const char *probe_installed(void) {
    assert(!root.raw_open && !root.view_open);
    ++boot_probes;
    return boot_error;
}

#define image_check_written_main probe_installed
#include "../src/session.c"
#undef image_check_written_main

static int in_session;
static void check_erase_record(void) {
    if (in_session) assert(install_state() == RUNNING);
}

static unsigned mounts;
static const char *card_present(void) {
    enum install_state state = install_state();
    assert(state == CHECKING || state == RUNNING);
    mounts++;
    return NULL;
}

static const char *missing_card(void) {
    return "missing";
}

#define SAVED_PATH (sizeof CARD + BACKUP_PATH)

#ifdef SDCR_BUILD
static void kernel_backup_path(char file[SAVED_PATH]) {
    char relative[BACKUP_PATH];
    assert(!backup_find(BACKUP_RECOVERY_KERNEL, ".bin", STOCK_KERNEL_SHA, relative));
    assert(!strncmp(relative, "backup/RecoveryKernel/", strlen("backup/RecoveryKernel/")));
    snprintf(file, SAVED_PATH, CARD "/%s", relative);
}

static void test_kernel_backup_failure(const char *path, const struct image *payload) {
    reset();
    /* The filesystem is not stock, but its kernel is. A failed kernel
     * backup must stop both install flows before either partition changes. */
    assert(!symlink("../data", CARD "/backup"));
    assert(reinstall_recovery(payload) && !unlink(CARD "/backup"));
    fault = OUTPUT_FULL;
    assert(prepare_install(path, payload, payload) && reinstall_recovery(payload));
    assert(!root.erases[0] && !kernel.erases[0] && !ota.erases[0] && install_state() == NO_REQUEST);
    assert(!rmdir(CARD "/backup/RecoveryKernel") && !rmdir(CARD "/backup"));
}
#endif

static void verify_stock_copy(void) {
    struct image saved;
    assert(access(BACKUP, F_OK) && errno == ENOENT && stock_backup_available());
    assert(!open_saved_stock(&saved) && !close(saved.fd));
#ifdef SDCR_BUILD
    assert(!open_kernel(&saved, 1) && !close(saved.fd));
#endif
}

static void remove_stock_copy(int keep_legacy) {
    char relative[BACKUP_PATH], file[sizeof CARD + BACKUP_PATH], sidecar[sizeof file + 12];
    assert(!find_stock(relative));
    snprintf(file, sizeof file, CARD "/%s", relative);
    snprintf(sidecar, sizeof sidecar, "%s.sha256.txt", file);
    assert(!unlink(sidecar) && !stock_backup_available());
    assert(restore_recovery());
    if (keep_legacy) assert(!rename(file, BACKUP) && stock_backup_available());
    else assert(!unlink(file));
    assert(!rmdir(CARD "/backup/Recovery"));
}

static void test_existing_backup(const char *path, const struct image *payload) {
    /* Even an unusable backup is the user's file. With stock still installed
     * it must neither block installation nor be silently replaced. */
    reset();
    memcpy(root.data[0], input, sizeof root.data[0]);
    memcpy(root.data[1], input + B, B);
    memcpy(root.data[2], input + 2 * B, 17);
    int fd = open(BACKUP, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && write(fd, "bad", 3) == 3 && !close(fd));
    assert(restore_recovery() && !ota.erases[0] && !root.erases[0]);
    assert(!prepare_install(path, payload, payload) && install_state() == READY);
    assert(!memcmp(ota.data[0], "ota:kernel2", 11));
    fd = open(BACKUP, O_RDONLY);
    char content[4];
    assert(fd >= 0 && read(fd, content, sizeof content) == 3 && !close(fd));
    assert(!memcmp(content, "bad", 3));
    assert(!rename(BACKUP, "old"));
    verify_stock_copy();
    remove_stock_copy(0);
    assert(!rename("old", BACKUP) && !truncate(BACKUP, STOCK_SIZE));
    assert(!stock_backup_available() && restore_recovery());
    assert(install_state() == READY && !memcmp(ota.data[0], "ota:kernel2", 11));
    assert(!unlink(BACKUP) && !clear_request());
}

static void test_reinstall(const char *path, const struct image *payload) {
    /* Only the middle of the old recovery differs from stock. The first
     * physical block is bad. No card space is needed to discard a custom OS. */
    reset();
    root.bad[0] = 1;
    memcpy(root.data[1], input, B);
    memcpy(root.data[2], input + B, B);
    memcpy(root.data[3], input + 2 * B, 17);
    root.data[2][51] ^= 1;
    const enum fault errors[] = {LOGICAL_DAMAGE, LOGICAL_SHORT, FAILED_READ, LOGICAL_ECC};
    for (unsigned i = 0; i < sizeof errors / sizeof *errors; ++i) {
        fault = errors[i];
        assert(prepare_install(path, payload, payload));
        assert(!root.erases[1] && !ota.erases[0] && install_state() == NO_REQUEST);
    }
    fault = OUTPUT_FULL;
    assert(!prepare_install(path, payload, payload));
    assert(access(BACKUP, F_OK) && errno == ENOENT);
    assert(!memcmp(root.data[2], input + B, B) && root.erases[2] == 1);
    assert(install_state() == READY && !memcmp(ota.data[0], "ota:kernel2", 11));
    assert(!clear_request());
#ifdef SDCR_BUILD
    memcpy(ota.data[0], "ota:kernel ", 11);
    const unsigned expected_erases = 2;
#else
    const unsigned expected_erases = 1;
#endif

    /* A previous installer may have saved modified bytes as a partition
     * dump. Never replace that file or let it become a restore source. */
    fault = OK;
    int fd = open(BACKUP, O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && write(fd, "old", 3) == 3 && !ftruncate(fd, 25 * MIB));
    assert(!prepare_install(path, payload, payload) && install_state() == READY);
    assert(root.erases[2] == 1 && ota.erases[0] == expected_erases);
    assert(restore_recovery() && install_state() == READY);
    assert(!close(fd));
    fd = open(BACKUP, O_RDONLY);
    char marker[3];
    assert(fd >= 0 && read(fd, marker, 3) == 3 && !memcmp(marker, "old", 3));
    assert(lseek(fd, 0, SEEK_END) == 25 * MIB && !close(fd));
    assert(!unlink(BACKUP) && !clear_request());
}

/* Same valid superblock, different content; include the whole final block. */
static void seed_previous(const struct image *payload) {
    for (unsigned i = 0; i < 3; ++i) {
        assert(!image_read_block(payload, i, root.data[i]));
        root.data[i][100] ^= 0x80;
    }
    uint64_t used = htole64(IMAGE_BYTES);
    memcpy(root.data[0] + 40, &used, sizeof used);
    memcpy(ota.data[0], "ota:kernel2", 11);
}

static void test_main_restore(const char *path, const struct image *payload) {
    struct request req;
    struct retry_image restore = {.action = RESTORE_PREVIOUS};
    struct retry_image retry = {0};
    reset();
    seed_previous(payload);
    assert(!make_request(&req, path, payload) && !publish_request(&req));
    assert(install_main(&restore, card_present) && install_state() == READY);
    assert(!main_backup_sha(restore.sha));

    /* A read mismatch, low space or an unsafe folder must stop before
     * any erase, leaving the original available for cancellation. */
    fault = LOGICAL_DAMAGE;
    assert(install_main(NULL, card_present) && install_state() == CHECKING);
    fault = OUTPUT_FULL;
    assert(install_main(&retry, card_present) && !root.erases[0] && !ota.erases[0]);
    assert(!main_backup_sha(restore.sha) && install_main(&restore, card_present));
    fault = OK;
    const unsigned phys[] = {1, 4, 5};
    static unsigned char previous[3][B];
    memcpy(previous, root.data, sizeof previous);
    reset();
    memcpy(ota.data[0], "ota:kernel2", 11);
    root.bad[0] = root.bad[2] = root.bad[3] = 1;
    for (unsigned i = 0; i < 3; ++i) memcpy(root.data[phys[i]], previous[i], B);
    hash_ctx *hash = hash_begin();
    assert(hash && !hash_update(hash, previous, sizeof previous) && !hash_end(hash, req.backup_sha));
    char hex[65], relative[BACKUP_PATH], file[SAVED_PATH], sidecar[SAVED_PATH + sizeof BACKUP_SUFFIX];
    sha_text(req.backup_sha, hex);
    assert(!rename(CARD "/backup/MainOS", CARD "/saved"));
    assert(!symlink("../saved", CARD "/backup/MainOS"));
    assert(install_main(&retry, card_present) && !root.erases[1] && !ota.erases[0]);
    assert(!unlink(CARD "/backup/MainOS") && !rename(CARD "/saved", CARD "/backup/MainOS"));
    assert(!cancel_install());

    /* A partial install followed by a reboot must restore exactly the
     * original good-block stream, never snapshot the half-written NAND. */
    memcpy(ota.data[0], "ota:kernel2", 11);
    unsigned flags = ota.erases[0];
    assert(!make_request(&req, path, payload) && !publish_request(&req));
    affected = 4;
    fault = SHORT_PROGRAM;
    assert(install_main(NULL, card_present));
    assert(root.programs[1] == 1 && root.programs[4] == 3 && !root.erases[5]);
    assert(read_request(&req) == RUNNING && req.backup_size == sizeof previous);
    assert(main_backup_sha(restore.sha) && cancel_install());
    assert(!backup_find(BACKUP_MAIN, ".squashfs", hex, relative));
    snprintf(file, sizeof file, CARD "/%s", relative);
    snprintf(sidecar, sizeof sidecar, "%s" BACKUP_SUFFIX, file);
    struct stat st;
    assert(!stat(file, &st) && st.st_size == sizeof previous);
    assert(!rename(sidecar, "checksum") && install_main(&restore, card_present));
    assert(root.erases[1] == 1 && !rename("checksum", sidecar));
    assert(install_main(NULL, card_present) && ota.erases[0] == flags);
    restore.sha[0] ^= 1;
    assert(install_main(&restore, card_present) && root.erases[1] == 1);
    assert(main_backup_sha(restore.sha));
    assert(install_main(&restore, missing_card));
    assert(!rename(file, CARD "/held") && install_main(&restore, card_present));
    assert(!rename(CARD "/held", file));
    int fd = open(file, O_RDWR);
    assert(fd >= 0 && pwrite(fd, "!", 1, B) == 1);
    assert(install_main(&restore, card_present) && root.erases[1] == 1);
    assert(pwrite(fd, previous[1], 1, B) == 1 && !close(fd));
    battery = "40\n";
    assert(install_main(&restore, card_present) && root.erases[1] == 1);
    battery = "78\n";
    /* No original install file needed. RETRY.SQUASHFS cannot hijack restore. */
    assert(!rename(path, CARD "/" RETRY_IMG));
    fault = ERASE_ERROR;
    assert(install_main(&restore, card_present) && install_state() == RUNNING);
    assert(cancel_install() && ota.erases[0] == flags && !boot_probes);
    affected = 1;
    fault = LOGICAL_DAMAGE;
    assert(install_main(&restore, card_present) && install_state() == RUNNING);
    assert(!boot_probes && ota.erases[0] == flags);
    fault = OK;
    boot_error = "Bad init or inittab";
    assert(install_main(&restore, card_present) && boot_probes == 1);
    assert(install_state() == RUNNING && ota.erases[0] == flags && cancel_install());
    boot_error = NULL;
    assert(!install_main(&restore, card_present) && boot_probes == 2);
    assert(!rename(CARD "/" RETRY_IMG, path));
    assert(install_state() == NO_REQUEST && !main_backup_sha(restore.sha));
    assert(install_main(&restore, card_present) && !memcmp(ota.data[0], "ota:kernel ", 11));
    for (unsigned i = 0; i < 3; ++i) assert(!memcmp(root.data[phys[i]], previous[i], B));
    assert(!root.erases[0] && !root.erases[2] && !root.erases[3] && !root.erases[5]);
    assert(!unlink(file) && !unlink(sidecar));
    mounts = 0;
}

static void test_old_running(const char *path, const struct image *payload) {
    reset();
    struct request req;
    assert(!make_request(&req, path, payload));
    memcpy(req.magic, "DISC-v1", 8);
    req.state = RUNNING;
    unsigned char legacy[248] = {0}, sha[SHA_LEN];
    memcpy(legacy, &req, 212);
    assert(!digest_request(&req, 212, legacy + 212));
    int fd = open(REQUEST, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && write(fd, legacy, sizeof legacy) == sizeof legacy && !close(fd));
    assert(install_state() == RUNNING && !main_backup_sha(sha) && cancel_install());
    struct retry_image choice = {.action = RESTORE_PREVIOUS};
    assert(install_main(&choice, card_present) && !root.erases[0]);
    /* Legacy post-erase retry still works even without a readable old OS. */
    choice.action = RETRY_ORIGINAL;
    assert(!install_main(&choice, card_present) && root.programs[0] == 1);
    assert(install_state() == NO_REQUEST && !main_backup_sha(sha));
    mounts = 0;
}

static void test_return_boundary(const char *path, const struct image *payload) {
    struct request req;
    assert(!make_request(&req, path, payload));
    reset();
    memcpy(ota.data[0], "ota:kernel2", 11);
    assert(!publish_request(&req));

    /* An initial matching block is not a write. Fail while comparing the
     * second, then simulate a restart by going back through the record. */
    assert(!image_read_block(payload, 0, root.data[0]));
    fault = SHORT_READ;
    assert(install_main(NULL, card_present) && install_state() == CHECKING);
    assert(!root.erases[0] && !root.erases[1] && !ota.erases[0]);
    assert(!cancel_install() && install_state() == NO_REQUEST);
    assert(!memcmp(ota.data[0], "ota:kernel ", 11));
    assert(cancel_install());

    /* Even a failed first erase is ambiguous. A missing SD on a later
     * attempt must not downgrade the record and allow a MainOS boot. */
    reset();
    seed_previous(payload);
    assert(!publish_request(&req));
    affected = 0;
    fault = ERASE_ERROR;
    assert(install_main(NULL, card_present) && root.erases[0] && !root.programs[0]);
    assert(install_state() == RUNNING && cancel_install());
    assert(install_main(&(struct retry_image){0}, missing_card) && cancel_install());
    assert(!ota.erases[0] && !memcmp(ota.data[0], "ota:kernel2", 11));

    /* Replace the failed medium. A damaged replacement, removal during
     * review or even a one-byte change after approval cannot authorize I/O. */
    unsigned attempts = root.erases[0];
    fault = OK;
    const char *replacement = CARD "/" RETRY_IMG;
    int fd = open(replacement, O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && write(fd, "bad", 3) == 3);
    struct retry_image choice = {0};
    assert(install_main(&choice, card_present) && choice.action == RETRY_ORIGINAL);
    assert(!image_read_block(payload, 0, output));
    assert(pwrite(fd, output, B, 0) == B);
    const char *check = CARD "/" RETRY_IMG ".sha256";
    int digest = open(check, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(digest >= 0 && write(digest, expected, 64) == 64 && !close(digest));
    assert(install_main(&choice, card_present) && choice.action == RETRY_ORIGINAL);
    assert(root.erases[0] == attempts && !ota.erases[0] && !unlink(check));
    assert(install_main(&choice, card_present) && choice.action == REVIEW_REPLACEMENT);
    assert(install_state() == RUNNING && cancel_install());
    choice.action = APPROVED_REPLACEMENT;
    assert(pwrite(fd, "x", 1, 120) == 1 && !close(fd));
    assert(install_main(&choice, card_present));
    assert(!unlink(replacement) && install_main(&choice, card_present));
    assert(root.erases[0] == attempts && !ota.erases[0] && install_state() == RUNNING);

    /* A fresh copy of the pinned bytes at the rescue location needs no
     * change of authorization, even when the original path is missing. */
    assert(!rename(path, replacement));
    choice.action = RETRY_ORIGINAL;
    assert(!install_main(&choice, card_present) && install_state() == NO_REQUEST);
    assert(!memcmp(ota.data[0], "ota:kernel ", 11) && root.erases[0] > attempts);
    assert(!rename(replacement, path));
}

#ifdef SDCR_BUILD
static void factory_flag(void) {
    memset(ota.data[0], 0xff, B);
    memset(ota.data[0], ' ', 256);
    memcpy(ota.data[0], "ota:backup", 10);
}
#endif

static void test_recovery_only(const struct image *payload) {
    reset();
    memcpy(ota.data[0], "ota:kernel ", 11);
    cmdline = "root=/dev/mtdblock_bbt_ro4";
    assert(reinstall_recovery(payload) && !root.erases[0]);
    cmdline = "root=/dev/mtdblock_bbt_ro2";
    battery = "40\n";
    assert(reinstall_recovery(payload) && !root.erases[0]);
    battery = "78\n";
    assert(!reinstall_recovery(payload));
    assert(!main_opens && !ota.erases[0] && install_state() == NO_REQUEST);
    assert(!memcmp(ota.data[0], "ota:kernel ", 11));
    assert(root.erases[0] && root.logical_reads && access(BACKUP, F_OK));
    assert(!memcmp(root.data[1], input + B, B));

    /* With stock installed, preserve it, and keep it through further
     * reinstalls, including one where verification fails. */
    reset();
#ifdef SDCR_BUILD
    factory_flag();
#endif
    memcpy(root.data[0], input, B);
    memcpy(root.data[1], input + B, B);
    memcpy(root.data[2], input + 2 * B, 17);
    assert(!reinstall_recovery(payload));
    verify_stock_copy();
#ifdef SDCR_BUILD
    assert(!ota.writable && !memcmp(ota.data[0], "ota:backup ", 11));
    assert(!check_sdcr() && kernel.programs[0] == 1);
    assert(!restore_recovery() && !ota.erases[0] && !ota.programs[0]);
    assert(!memcmp(ota.data[0], "ota:backup ", 11));
    assert(!memcmp(root.data, input, STOCK_SIZE));
    assert(kernel.programs[0] == 2 && !kernel.data[0][0] && !kernel.data[2][16]);
    assert(check_sdcr() && !restore_recovery() && kernel.erases[0] == 2);
#endif
    root.data[0][0] ^= 1;
    fault = LOGICAL_DAMAGE;
    assert(reinstall_recovery(payload));
    verify_stock_copy();
    assert(!main_opens && !ota.erases[0] && install_state() == NO_REQUEST);
    remove_stock_copy(0);
}

static void test_checksums(const char *path, const struct image *payload) {
    const char *checksum = CARD "/image version 1.squashfs.sha256";
    char sha[65];
    sha_text(payload->sha, sha);
    struct image candidate;
    int fd = open(checksum, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0 && write(fd, sha, 64) == 64);
    assert(!open_main_image(&candidate, path) && !close(candidate.fd));
    assert(dprintf(fd, " *./image version 1.squashfs\r\n") > 0);
    assert(!open_main_image(&candidate, path) && !close(candidate.fd));
    assert(!ftruncate(fd, 0) && !lseek(fd, 0, SEEK_SET));
    assert(dprintf(fd, "%s  other.squashfs\n", sha) > 0);
    assert(open_main_image(&candidate, path));
    assert(!ftruncate(fd, 0) && !lseek(fd, 0, SEEK_SET));
    assert(dprintf(fd, "%s  image version 1.squashfs\n", sha) > 0);
    assert(!open_main_image(&candidate, path) && !close(candidate.fd));
    assert(pwrite(fd, sha[0] == '0' ? "1" : "0", 1, 0) == 1);
    assert(open_main_image(&candidate, path));
    assert(!ftruncate(fd, 63) && !close(fd));
    assert(open_main_image(&candidate, path) && !unlink(checksum));
}

static void test_flash_logs(const char *path, const struct image *payload) {
    reset();
#ifdef SDCR_BUILD
    kernel.data[1][49] = 1; /* Unknown kernel, not an original to save. */
#endif
    /* A legacy file must survive the injected readback fault. */
    int fd = open(BACKUP, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && !close(fd));
    root.bad[0] = 1;
    fault = VERIFY_ECC_ONCE;
    assert(!prepare_install(path, payload, payload));
    assert(root.programs[1] == 2 && !root.programs[0]);
    assert(!unlink(BACKUP));
#ifdef SDCR_BUILD
    assert(reinstall_recovery(payload) && install_state() == READY);
    assert(!cancel_install());
#endif
    assert(!reinstall_recovery(payload));
    FILE *app = fopen(CARD "/disc-install.log", "r");
    char line[512];
    unsigned count = 0;
    int ecc = 0;
    assert(app);
    while (fgets(line, sizeof line, app)) {
        if (strstr(line, "stage=program via=raw logical=0 physical=1") &&
            strstr(line, "ecc_failed=1")) ecc = 1;
        if (!strstr(line, "NAND mtd4:")) continue;
        if (!count) assert(strstr(line, "blocks=3 rewritten=3 skipped=0 raw_verified=3 boot_read=3 "
                                       "erase_attempts=4 retries=1 bad_blocks=1 result=verified"));
        else assert(strstr(line, "blocks=3 rewritten=0 skipped=3 raw_verified=3 boot_read=3 "
                                 "erase_attempts=0 retries=0 bad_blocks=1 result=verified"));
        ++count;
    }
    assert(ecc && count == 2 && !fclose(app));
    assert(access(CARD "/backup", F_OK) && errno == ENOENT);

    struct request req;
    assert(!make_request(&req, path, payload) && !publish_request(&req));
    reset();
    assert(!image_read_block(payload, 0, root.data[0]));
    FILE *log = tmpfile();
    int saved = dup(STDERR_FILENO);
    assert(log && saved >= 0 && dup2(fileno(log), STDERR_FILENO) >= 0);
    fault = FAILED_VERIFY;
    assert(install_main(NULL, card_present) && install_state() == RUNNING && !ota.erases[0]);
    fault = LOGICAL_DAMAGE;
    assert(install_main(&(struct retry_image){0}, card_present) && !ota.erases[0]);
    fault = OK;
    assert(!install_main(&(struct retry_image){0}, card_present));
    assert(dup2(saved, STDERR_FILENO) >= 0 && !close(saved));
    rewind(log);
    count = 0;
    int diagnostic = 0;
    while (fgets(line, sizeof line, log)) {
        if (strstr(line, "Diagnostic mtd2: logical=1 physical=1") &&
            strstr(line, "raw_matches=source")) diagnostic = 1;
        if (!strstr(line, "NAND mtd")) continue;
        assert(strstr(line, "mtd2: blocks=3"));
        if (!count) assert(strstr(line, "rewritten=0 skipped=1 raw_verified=1 boot_read=0 "
                                        "erase_attempts=3 retries=2 bad_blocks=0 result=Uncorrectable"));
        if (count == 1) assert(strstr(line, "rewritten=1 skipped=2 raw_verified=3 boot_read=3") &&
                               strstr(line, "result=NAND boot view SHA mismatch"));
        if (count == 2) assert(strstr(line, "rewritten=0 skipped=3 raw_verified=3 boot_read=3") &&
                               strstr(line, "result=verified"));
        ++count;
    }
    assert(count == 3 && diagnostic && !fclose(log));
    mounts = 0;
}

#ifdef SDCR_BUILD
static const char *run_export(char relative[BACKUP_PATH]) {
    exporting = 1;
    const char *err = export_spl(relative);
    exporting = 0;
    assert(!boot_fd && !ota.raw_open);
    return err;
}

static void test_spl_export(void) {
    char first[BACKUP_PATH], second[BACKUP_PATH];
    reset();
    assert(!device_lock(0) && run_export(first));
    device_unlock();
    cmdline = "root=/dev/mtdblock_bbt_ro4";
    assert(run_export(first));
    cmdline = "root=/dev/mtdblock_bbt_ro2";
    battery = "40\n";
    assert(run_export(first));
    battery = "78\n";
    ota.bad[0] = 1;
    assert(run_export(first));
    ota.bad[0] = 0;
    table = TABLE "mtd8: 00200000 00020000 \"uboot\"\n";
    assert(run_export(first));
    table = TABLE;
    fault = WRONG_KERNEL_OFFSET;
    assert(run_export(first) && !boot_opens);
    const enum fault failures[] = {BOOT_NODE, BOOT_SIZE, BOOT_BAD, BOOT_MARKER, BOOT_OOB_ERROR,
        BOOT_STATS, BOOT_INITIAL_ECC, BOOT_CORRECTED, BOOT_FAILED, BOOT_SHORT, OTA_DURING_READ};
    for (unsigned i = 0; i < sizeof failures / sizeof *failures; ++i) {
        fault = failures[i];
        assert(run_export(first) && boot_opens == i + 1);
        assert(access(CARD "/backup", F_OK) && errno == ENOENT);
    }
    reset();
    /* No SDCR files, no usable NAND profile and a non-erased, unrecognized
     * SPL tail: still preserve every physical byte, but never offer a flash. */
    assert(access(RECOVERY_KERNEL_IMG, F_OK) && access(RECOVERY_IMG, F_OK));
    factory_flag();
    probe_log = PROBE_LINE("ad", "ff");
    spare_bytes = 96;
    strength = "?\n";
    assert(!symlink("../data", CARD "/backup") && run_export(first));
    assert(!unlink(CARD "/backup"));
    assert(!run_export(first) && !run_export(second) && strcmp(first, second));
    assert(boot_reads == 16 && markers == 32 && !probe_calls);
    assert(!ota.writable && !ota.programs[0] && !memcmp(ota.data[0], "ota:backup ", 11));
    assert(install_state() == NO_REQUEST && !stock_backup_available());
    for (int i = 0; i < 2; ++i) {
        const char *relative = i ? second : first;
        assert(!strncmp(relative, "backup/SPL/", 11) && backup_timestamp(relative + 11));
        assert(!strcmp(relative + 31, ".bin"));
        struct image copy;
        assert(!backup_open(&copy, BACKUP_SPL, relative) && copy.file_size == SPL_BYTES);
        for (unsigned block = 0; block < 16; ++block) {
            assert(!image_read_block(&copy, block, output));
            for (unsigned j = 0; j < B; ++j) assert(output[j] == 0x40 + block);
        }
        assert(!close(copy.fd));
        char file[SAVED_PATH], sidecar[SAVED_PATH + sizeof BACKUP_SUFFIX];
        snprintf(file, sizeof file, CARD "/%s", relative);
        snprintf(sidecar, sizeof sidecar, "%s" BACKUP_SUFFIX, file);
        assert(!unlink(sidecar) && backup_open(&copy, BACKUP_SPL, relative));
        assert(!unlink(file));
    }
    assert(!rmdir(CARD "/backup/SPL") && !rmdir(CARD "/backup"));
    spare_bytes = 128;
}

static void test_kernel_coverage(const char *path, const struct image *payload) {
    reset();
    const char *invalid[] = {
        PROBE_LINE("ad", "ff"), PROBE_LINE("0b", "12") PROBE_LINE("e5", "b2"),
        "<6>" DISC_PROBE_PREFIX " = 0x0b, id_device = 0x12", PROBE_LINE("0b", "f2")
    };
    for (unsigned i = 0; i < sizeof invalid / sizeof *invalid; ++i) {
        probe_log = invalid[i];
        assert(reinstall_recovery(payload) && prepare_install(path, payload, payload) && boot_sdcr());
    }
    probe_log = PROBE_LINE("0b", "12");
    strength = "3\n";
    assert(reinstall_recovery(payload) && prepare_install(path, payload, payload));
    strength = "7\n";
    recovery_ids = "0bf2";
    assert(reinstall_recovery(payload) && prepare_install(path, payload, payload) && restore_recovery());
    recovery_ids = "0b12";
    main_ids = "0bf2";
    assert(prepare_install(path, payload, payload));
    assert(!root.erases[0] && !kernel.erases[0] && !ota.erases[0] && install_state() == NO_REQUEST);
    /* A kernel that only supports Recovery is sufficient for SDCR alone.
     * Neither a valid SPL nor access to /dev/mtd0 is required. */
    assert(!reinstall_recovery(payload) && !check_sdcr() && !boot_opens);
    probe_log = "";
    assert(check_sdcr() && boot_sdcr() && !ota.erases[0]);
    /* With no probe, require *all* geometrically matching profiles. */
    char covered[5 * DISC_PROFILE_COUNT];
    unsigned used = 0;
    for (unsigned i = 0; i < DISC_PROFILE_COUNT; ++i) {
        const struct disc_profile *candidate = &disc_profiles[i];
        if (candidate->spare == 128 && candidate->ecc_max == 8)
            used += snprintf(covered + used, sizeof covered - used, "%s%04x",
                             used ? "," : "", candidate->id);
    }
    recovery_ids = covered;
    assert(!check_sdcr());
    recovery_ids = main_ids = "0b12,0bf2";
}

static void test_sdcr_boot(const struct image *payload) {
    reset();
    root.bad[0] = 1;
    for (unsigned i = 0; i < 3; ++i) assert(!image_read_block(payload, i, root.data[i + 1]));
    memset(kernel.data, CUSTOM_BYTE, PACKAGED_KERNEL_SIZE);
    assert(installer_log()); /* The applet opens its log before the card is removed. */
    assert(!rename(CARD, "removed"));
    cmdline = "root=/dev/mtdblock_bbt_ro4";
    assert(check_sdcr() && boot_sdcr());
    cmdline = "root=/dev/mtdblock_bbt_ro2";
    assert(!device_lock(0));
    assert(check_sdcr() && boot_sdcr());
    device_unlock();
    assert(!root.logical_reads && !kernel.logical_reads && !ota.erases[0]);
    assert(!check_sdcr());
    assert(root.direct && root.logical_reads == 3 && !root.writable && !ota.writable);
    assert(kernel.direct && kernel.logical_reads == 3 && !kernel.writable);
    kernel.data[2][16] ^= 1;
    assert(check_sdcr() && boot_sdcr());
    kernel.data[2][16] ^= 1;
    root.data[3][16] ^= 1;
    assert(boot_sdcr());
    root.data[3][16] ^= 1;
    package_size = payload->size - 1;
    assert(check_sdcr());
    package_size = payload->size + 1;
    assert(boot_sdcr());
    package_size = 0;
    assert(boot_sdcr());
    package_size = UINT64_MAX;
    assert(boot_sdcr());
    package_size = payload->size;
    package_sha[0] ^= 1;
    assert(check_sdcr() && boot_sdcr());
    package_sha[0] ^= 1;
    const enum fault errors[] = {FAILED_READ, LOGICAL_ECC, LOGICAL_DAMAGE, LOGICAL_SHORT,
                                 SHORT_READ, DIRECT_UNAVAILABLE, MOUNTED, MAP_CHANGED};
    for (unsigned i = 0; i < sizeof errors / sizeof *errors; ++i) {
        fault = errors[i];
        assert(boot_sdcr());
        root.bad[199] = 0;
        fault_kernel = 1;
        assert(boot_sdcr());
        kernel.bad[63] = 0;
        fault_kernel = 0;
    }
    fault = OK;
    ota.bad[0] = 1;
    assert(boot_sdcr());
    ota.bad[0] = 0;
    battery = "40\n";
    assert(!check_sdcr() && boot_sdcr());
    assert(!ota.erases[0] && !memcmp(ota.data[0], "ota:kernel ", 11));
    battery = "78\n";
    ota.data[0][10] = 0;
    assert(!boot_sdcr());
    assert(!memcmp(ota.data[0], "ota:kernel2", 11) && ota.programs[0] == 1);
    assert(!main_opens && !root.writable && install_state() == NO_REQUEST);
    assert(!root.erases[1] && !root.erases[2] && !root.erases[3]);
    memcpy(ota.data[0], "ota:kernel ", 11);
    affected = 0;
    fault = CORRUPT_PROGRAM;
    assert(boot_sdcr() && ota.programs[0] == 2);
    assert(!rename("removed", CARD));
}

static void test_sdcr_guards(const char *path, const struct image *payload) {
    /* Use a valid stock backup so restore can fail only at the guard. */
    reset();
    verify_stock_copy();
    memset(kernel.data, CUSTOM_BYTE, PACKAGED_KERNEL_SIZE);
    for (unsigned i = 0; i < 3; ++i) assert(!image_read_block(payload, i, root.data[i]));
    struct request req;
    assert(!make_request(&req, path, payload));
    factory_flag();
    const enum install_state states[] = {READY, CHECKING, RUNNING, INVALID_REQUEST, NO_REQUEST};
    for (unsigned i = 0; i < sizeof states / sizeof *states; ++i) {
        if (states[i] == NO_REQUEST) memcpy(ota.data[0], "ota:kernel2", 11);
        else if (states[i] == INVALID_REQUEST) {
            int fd = open(REQUEST, O_WRONLY | O_CREAT | O_EXCL, 0600);
            assert(fd >= 0 && !close(fd));
        } else {
            req.state = states[i];
            assert(!publish_request(&req));
        }
        assert(check_sdcr() && boot_sdcr());
        assert(reinstall_recovery(payload) && prepare_install(path, payload, payload));
        char relative[BACKUP_PATH];
        assert(run_export(relative) && !boot_opens);
        assert(restore_recovery() && install_state() == states[i]);
        assert(!root.logical_reads && !kernel.logical_reads && !root.erases[0] && !ota.erases[0]);
        assert(!clear_request());
    }
    const char *invalid[] = {"ota:kernelX", "ota:backup2", "ota:kernel2-extra", "", "ota:backup"};
    for (unsigned i = 0; i < sizeof invalid / sizeof *invalid; ++i) {
        memset(ota.data[0], ' ', 256);
        memcpy(ota.data[0], invalid[i], strlen(invalid[i]));
        if (!strcmp(invalid[i], "ota:backup")) ota.data[0][255] = 0;
        assert(check_sdcr() && boot_sdcr());
        assert(reinstall_recovery(payload) && prepare_install(path, payload, payload));
        char relative[BACKUP_PATH];
        assert(run_export(relative) && !boot_opens);
        assert(restore_recovery() && install_state() == NO_REQUEST);
        assert(!root.logical_reads && !kernel.logical_reads && !root.erases[0] && !ota.erases[0]);
    }
}

static void test_sdcr_pair(const char *path, const struct image *payload) {
    reset();
    verify_stock_copy();
    assert(reinstall_recovery(&img)); /* Stock root with the branded kernel is not an install. */
    assert(!rename(RECOVERY_KERNEL_IMG, CARD "/" RECOVERY_KERNEL_IMG));
    assert(prepare_install(path, payload, payload)); /* No root-level fallback. */
    char file[SAVED_PATH], sidecar[SAVED_PATH + sizeof BACKUP_SUFFIX];
    kernel_backup_path(file);
    snprintf(sidecar, sizeof sidecar, "%s" BACKUP_SUFFIX, file);
    assert(!link(file, RECOVERY_KERNEL_IMG));
    assert(reinstall_recovery(payload)); /* Same length, wrong role. */
    assert(!unlink(RECOVERY_KERNEL_IMG));
    int fd = open(RECOVERY_KERNEL_IMG, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0 && !ftruncate(fd, PACKAGED_KERNEL_SIZE - 1) && !close(fd));
    assert(prepare_install(path, payload, payload));
    assert(!rename(CARD "/" RECOVERY_KERNEL_IMG, RECOVERY_KERNEL_IMG));
    /* No fallback to a stock image left over in an older applet folder. */
    assert(!rename(file, "stock-recovery-kernel.bin"));
    assert(!stock_backup_available() && restore_recovery());
    assert(!link(RECOVERY_KERNEL_IMG, file));
    assert(!stock_backup_available() && restore_recovery());
    /* A matching sidecar for the wrong image is not a stock identity. */
    assert(!rename(sidecar, "saved-sha"));
    fd = open(sidecar, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0 && dprintf(fd, "%s  %s\n", kernel_sha, strrchr(file, '/') + 1) > 0 && !close(fd));
    assert(!stock_backup_available() && restore_recovery());
    assert(!unlink(sidecar) && !rename("saved-sha", sidecar));
    assert(!unlink(file) && !rename("stock-recovery-kernel.bin", file));
    assert(!rename(sidecar, "held") && !stock_backup_available() && restore_recovery());
    assert(!rename("held", sidecar) && stock_backup_available());
    assert(!root.erases[0] && !kernel.erases[0] && !ota.erases[0] && install_state() == NO_REQUEST);

    struct nand *n;
    table = TABLE "mtd1: 00800000 00020000 \"kernel2\"\n";
    assert(nand_open(&n, PART_RECOVERY_KERNEL, NULL));
    table = "mtd3: 00800000 00020000 \"kernel\"\n";
    assert(nand_open(&n, PART_RECOVERY_KERNEL, NULL));
    table = "mtd3: 01000000 00020000 \"kernel2\"\n";
    assert(nand_open(&n, PART_RECOVERY_KERNEL, NULL));
    table = TABLE;
    fault = WRONG_KERNEL_OFFSET;
    assert(reinstall_recovery(payload) && restore_recovery() && prepare_install(path, payload, payload));
    fault = LOGICAL_DAMAGE;
    fault_kernel = 1;
    assert(prepare_install(path, payload, payload));
    fault = OK;
    memset(kernel.bad + 2, 1, 62);
    assert(reinstall_recovery(payload) && !root.erases[0] && !kernel.erases[0] && !ota.erases[0]);

    reset();
    fault = POWER_AFTER_ROOT;
    assert(prepare_install(path, payload, payload));
    assert(root.programs[0] && !kernel.erases[0] && !ota.erases[0] && install_state() == NO_REQUEST);

    /* A short program never advances to the next physical block, arms
     * an automatic install, or prevents repair from MainOS after restart. */
    reset();
    factory_flag();
    kernel.bad[1] = 1;
    affected = 2;
    fault_kernel = 1;
    fault = SHORT_PROGRAM;
    assert(prepare_install(path, payload, payload));
    assert(root.programs[0] && kernel.programs[0] == 1 && kernel.programs[2] == 3 && !kernel.erases[3]);
    assert(!ota.erases[0] && install_state() == NO_REQUEST && !memcmp(ota.data[0], "ota:backup ", 11));
    fault = OK;
    assert(check_sdcr() && boot_sdcr() && !ota.erases[0]);
    verify_stock_copy();
    assert(!reinstall_recovery(payload) && !check_sdcr());
    assert(root.erases[0] == 1 && kernel.erases[0] == 1 && kernel.erases[2] == 4 && kernel.erases[3] == 1);
    kernel.data[3][17] = 0; /* Outside the uImage: no erase for padding alone. */
    assert(!reinstall_recovery(payload) && kernel.erases[3] == 1);
    assert(!restore_recovery() && !memcmp(root.data, input, STOCK_SIZE));
    assert(!kernel.data[0][0] && !kernel.data[2][0] && !kernel.data[3][16] && !kernel.erases[1]);
    assert(!ota.erases[0] && install_state() == NO_REQUEST);
    verify_stock_copy();

    reset();
    fault_kernel = 1;
    fault = DAMAGE_AFTER_WRITE;
    assert(prepare_install(path, payload, payload));
    assert(kernel.programs[2] && !ota.erases[0] && install_state() == NO_REQUEST);
    fault = OK;
    assert(!prepare_install(path, payload, payload) && install_state() == READY);
    assert(kernel.erases[0] == 1 && ota.programs[0] == 1 && !memcmp(ota.data[0], "ota:kernel2", 11));
    assert(!cancel_install());
}
#endif

static void test_transaction(void) {
    char dir[] = "/tmp/disc-session-XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir) && !mkdir(CARD, 0700) && !mkdir(STATE_DIR, 0700));
    const char *path = CARD "/image version 1.squashfs";
    unsigned char header[128] = {
        'h', 's', 'q', 's', [14] = 2, [20] = 3, [22] = 17, [28] = 4, [40] = 120
    };
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0 && write(fd, input, sizeof input) == sizeof input);
    assert(pwrite(fd, header, sizeof header, 0) == sizeof header);
    struct image payload;
    assert(!open_main_image(&payload, path));
    sha_text(img.sha, expected);
    test_checksums(path, &payload);
#ifdef SDCR_BUILD
    test_spl_export();
    package_fixture(&payload);
    test_sdcr_boot(&payload);
    test_kernel_backup_failure(path, &payload);
#endif
    test_flash_logs(path, &payload);
    test_main_restore(path, &payload);
    test_old_running(path, &payload);
    assert(install_state() == NO_REQUEST && !valid_path("../image.squashfs"));
    assert(!valid_path(APP_FOLDER "/../image.squashfs") && !valid_path(RECOVERY_IMG));
    assert(valid_path(APP_FOLDER "/image version 1.squashfs"));
    assert(!power_good(40, -1, -1) && power_good(41, -1, -1));
    assert(!power_good(-1, -1, -1) && !power_good(101, -1, -1));
    assert(power_good(0, 0x16, 0x24) && !power_good(0, 0x36, 0x24));
    assert(!power_good(0, 0, 0xe4) && !power_good(0, 0, 0x20));
    battery = NULL;
    soc = 78;
    assert(check_power()); /* Gauge not ready. */
    ready = 0x0c;
    assert(!check_power());
    soc = 40;
    assert(check_power());
    soc = 255;
    assert(check_power());
    battery = "78\n";
    assert(device_lock(1));
    assert(!device_lock(0) && device_lock(0));
    device_unlock();
    test_existing_backup(path, &payload);

    reset();
    root.bad[0] = 1;
    memcpy(root.data[1], input, B);
    memcpy(root.data[2], input + B, B);
    memcpy(root.data[3], input + 2 * B, 17);
    battery = "40\n";
    assert(prepare_install(path, &payload, &payload) && !ota.erases[0] && !root.erases[1]);
    battery = "75\n";
    fault = OUTPUT_FULL;
    assert(prepare_install(path, &payload, &payload));
    assert(access(BACKUP, F_OK) && !ota.erases[0] && !root.erases[1]);
    fault = OK;

    assert(!prepare_install(path, &payload, &payload));
    verify_stock_copy();
    assert(install_state() == READY);
    assert(!memcmp(ota.data[0], "ota:kernel2", 11));
    assert(install_main(NULL, missing_card) && install_state() == CHECKING);
    assert(install_main(NULL, card_present) && !mounts);
    battery = "40\n";
    assert(cancel_install() && install_state() == CHECKING && ota.erases[0] == 1);
    battery = "78\n";
    assert(!cancel_install() && install_state() == NO_REQUEST);
    assert(!memcmp(ota.data[0], "ota:kernel ", 11));
    assert(!prepare_install(path, &payload, &payload));
    assert(install_main(NULL, missing_card) && install_state() == CHECKING);
    assert(pwrite(fd, "!", 1, B + 51) == 1);
    reset();
    assert(install_main(&(struct retry_image){0}, card_present) && mounts == 1 && !root.erases[0] && !ota.erases[0]);
    assert(install_state() == CHECKING);
    assert(pwrite(fd, input + B + 51, 1, B + 51) == 1);
    seed_previous(&payload);
    fault = DAMAGE_AFTER_WRITE;
    assert(install_main(&(struct retry_image){0}, card_present) && root.erases[0] && !ota.erases[0]);
    assert(install_state() == RUNNING && install_main(NULL, card_present) && mounts == 2);
    assert(install_main(&(struct retry_image){0}, missing_card) && install_state() == RUNNING);
    assert(cancel_install() && !ota.erases[0]);
    fault = OK;
    assert(!install_main(&(struct retry_image){0}, card_present) && mounts == 3);
    assert(install_state() == NO_REQUEST && root.erases[0] == 1);
    assert(!memcmp(ota.data[0], "ota:kernel ", 11));
    unsigned char stale[SHA_LEN];
    assert(!main_backup_sha(stale));
    assert(install_main(&(struct retry_image){.action = RESTORE_PREVIOUS}, card_present));
    assert(install_main(&(struct retry_image){0}, card_present) && mounts == 3);

    /* Recovery verification failure may not arm a reboot. A torn request
     * is not a stock boot or a retry. A verified legacy backup remains usable. */
    reset();
    fault = LOGICAL_DAMAGE;
    assert(prepare_install(path, &payload, &payload) && !ota.erases[0]);
    assert(install_state() == NO_REQUEST);
    verify_stock_copy();
    fault = OK;
    assert(!prepare_install(path, &payload, &payload));
    int record = open(REQUEST, O_WRONLY);
    assert(record >= 0 && pwrite(record, "!", 1, 16) == 1);
    assert(install_state() == INVALID_REQUEST && install_main(&(struct retry_image){0}, card_present));
    assert(cancel_install() && !memcmp(ota.data[0], "ota:kernel2", 11));
    assert(!ftruncate(record, 8) && !close(record));
    assert(install_state() == INVALID_REQUEST && install_main(NULL, card_present));
#ifdef SDCR_BUILD
    assert(restore_recovery() && install_state() == INVALID_REQUEST);
    assert(!clear_request());
    test_kernel_coverage(path, &payload);
    test_sdcr_guards(path, &payload);
    test_sdcr_pair(path, &payload);
    reset();
#endif
    remove_stock_copy(1);
    assert(!truncate(BACKUP, 25 * MIB) && !restore_recovery());
    assert(install_state() == NO_REQUEST && !memcmp(root.data[0], input, B));
    reset();
    root.bad[0] = root.bad[2] = root.bad[3] = 1;
    assert(!truncate(BACKUP, 25 * MIB - 3 * B) && !restore_recovery());
    assert(!memcmp(root.data[1], input, B) && !memcmp(root.data[4], input + B, B));
    assert(!memcmp(root.data[5], input + 2 * B, 17) && root.data[5][17] == 0xff);
    int damaged = open(BACKUP, O_WRONLY);
    assert(damaged >= 0 && pwrite(damaged, "!", 1, B) == 1 && !close(damaged));
    reset();
    assert(restore_recovery() && !root.erases[0] && !ota.erases[0]);
    assert(!unlink(BACKUP));
    test_reinstall(path, &payload);
    test_return_boundary(path, &payload);
    test_recovery_only(&payload);
#ifdef SDCR_BUILD
    char file[SAVED_PATH], sidecar[SAVED_PATH + sizeof BACKUP_SUFFIX];
    kernel_backup_path(file);
    snprintf(sidecar, sizeof sidecar, "%s" BACKUP_SUFFIX, file);
    assert(!unlink(RECOVERY_KERNEL_IMG) && !unlink(file) && !unlink(sidecar));
    assert(!rmdir(CARD "/backup/RecoveryKernel")); /* Reinstalls never made a duplicate. */
#endif
    assert(!close(fd) && !close(payload.fd));
    assert(!unlink(path) && !unlink("lock") && !unlink(CARD "/disc-install.log"));
    DIR *backups = opendir(CARD "/backup/MainOS");
    assert(backups);
    struct dirent *entry;
    while ((entry = readdir(backups))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        assert(backup_timestamp(entry->d_name));
        assert(!strcmp(entry->d_name + 20, ".squashfs") ||
               !strcmp(entry->d_name + 20, ".squashfs" BACKUP_SUFFIX));
        assert(!unlinkat(dirfd(backups), entry->d_name, 0));
    }
    assert(!closedir(backups) && !rmdir(CARD "/backup/MainOS") && !rmdir(CARD "/backup"));
    assert(!rmdir(CARD) && !rmdir(STATE_DIR) && !chdir("/") && !rmdir(dir));
}

int main(void) {
    char path[] = "/tmp/nand-test-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    for (unsigned i = 0; i < sizeof input; ++i) input[i] = (unsigned char)(i + i / B);
    assert(write(fd, input, sizeof input) == (ssize_t)sizeof input);
    assert(!image_open(&img, path, sizeof input));
    assert(!unlink(path));
    test_preflight();
    test_mapping();
    spare_bytes = 128; /* XT26G02C: same bad-block map and payload, larger spare area. */
    test_mapping();
    test_interruptions(fd);
    test_verification();
    const enum partition parts[] = {PART_MAIN, PART_RECOVERY};
    for (unsigned i = 0; i < sizeof parts / sizeof *parts; ++i) {
        test_backup_then_flash(parts[i]);
        test_mismatch_log(parts[i], LOGICAL_DAMAGE);
        test_mismatch_log(parts[i], MEDIA_DAMAGE);
        test_mismatch_log(parts[i], DIAGNOSTIC_ECC);
    }
    test_flag();
    in_session = 1;
    test_transaction();
    assert(!close(fd) && !close(img.fd));
    puts("NAND and two-boot transaction tests passed");
    return 0;
}
