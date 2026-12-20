#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <linux/major.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>
#include "image.h"

_Static_assert(sizeof(off_t) >= 8, "Build with -D_FILE_OFFSET_BITS=64");

/* The Ingenic sysroot lacks the headers for the device's libcrypto 1.1. */
struct evp_md_st;
struct engine_st;
extern hash_ctx *EVP_MD_CTX_new(void);
extern void EVP_MD_CTX_free(hash_ctx *);
extern const struct evp_md_st *EVP_sha256(void);
extern int EVP_DigestInit_ex(hash_ctx *, const struct evp_md_st *, struct engine_st *);
extern int EVP_DigestUpdate(hash_ctx *, const void *, size_t);
extern int EVP_DigestFinal_ex(hash_ctx *, unsigned char *, unsigned *);
extern unsigned char *SHA256(const unsigned char *, size_t, unsigned char *);

void sha_text(const unsigned char digest[SHA_LEN], char out[65]) {
    static const char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < SHA_LEN; i++) {
        out[2*i] = digits[digest[i] >> 4];
        out[2*i+1] = digits[digest[i] & 15];
    }
    out[64] = 0;
}

int hash_block(const void *buf, size_t n, unsigned char digest[SHA_LEN]) {
    return SHA256(buf, n, digest) ? 0 : -1;
}

hash_ctx *hash_begin(void) {
    hash_ctx *ctx = EVP_MD_CTX_new();
    if (ctx && EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) != 1) {
        EVP_MD_CTX_free(ctx);
        return NULL;
    }
    return ctx;
}

int hash_update(hash_ctx *ctx, const void *buf, size_t n) {
    return ctx && EVP_DigestUpdate(ctx, buf, n) == 1 ? 0 : -1;
}

int hash_end(hash_ctx *ctx, unsigned char out[SHA_LEN]) {
    unsigned n = 0;
    int ok = ctx && out && EVP_DigestFinal_ex(ctx, out, &n) == 1 && n == SHA_LEN;
    EVP_MD_CTX_free(ctx);
    return ok ? 0 : -1;
}

static int same_size(const struct image *img) {
    struct stat st;
    return !fstat(img->fd, &st) && (uint64_t)st.st_size == img->file_size;
}

/* Return the count of unpadded bytes, or zero on failure. Offsets and counts
 * are bounded before conversion to off_t and the target's 32-bit size_t. */
static size_t load_block(const struct image *img, unsigned i, unsigned char *buf,
                         unsigned char digest[SHA_LEN]) {
    uint64_t off = (uint64_t)i * BLOCK_SIZE_BYTES;
    if (i >= MAX_BLOCKS || off >= img->size) return 0;
    uint64_t left = img->size - off;
    size_t n = left < BLOCK_SIZE_BYTES ? (size_t)left : BLOCK_SIZE_BYTES;
    size_t done = 0;
    while (done < n) {
        ssize_t got = pread(img->fd, buf + done, n - done, (off_t)(off + done));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return 0;
        done += (size_t)got;
    }
    return hash_block(buf, n, digest) ? 0 : n;
}

const char *image_read_block(const struct image *img, unsigned i, unsigned char *buf) {
    unsigned char digest[SHA_LEN];
    size_t n = load_block(img, i, buf, digest);
    if (!n) return "Image read failed";
    if (memcmp(digest, img->blocks[i], SHA_LEN) || !same_size(img)) return "Image changed";
    if (n < BLOCK_SIZE_BYTES) memset(buf + n, 0xff, BLOCK_SIZE_BYTES - n);
    return NULL;
}

static const char *scan_image(struct image *img, uint64_t limit, int backup) {
    struct stat st;
    if (fstat(img->fd, &st) || !S_ISREG(st.st_mode)) return "Not a regular file";
    if (st.st_size <= 0) return "Empty image";
    img->file_size = (uint64_t)st.st_size;
    img->size = img->file_size;
    if (backup) {
        /* Legacy nanddump omitted whole bad eraseblocks. Only the complete
         * stock prefix is hashed and restored, never the unused tail. */
        const uint64_t partition = 25u * 1024u * 1024u;
        if (!limit || img->file_size < limit || img->file_size > partition ||
            (img->file_size != limit && img->file_size % BLOCK_SIZE_BYTES))
            return "Bad backup size";
        img->size = limit;
    }
    if (img->size > limit || img->size > (uint64_t)MAX_BLOCKS * BLOCK_SIZE_BYTES)
        return "Image too large";

    /* Release the scratch block before the NAND writer needs its buffers. */
    unsigned char *buf = malloc(BLOCK_SIZE_BYTES);
    if (!buf) return "Out of memory";
    hash_ctx *ctx = hash_begin();
    const char *err = ctx ? NULL : "SHA-256 unavailable";
    unsigned count = (unsigned)((img->size + BLOCK_SIZE_BYTES - 1) / BLOCK_SIZE_BYTES);
    for (unsigned i = 0; !err && i < count; ++i) {
        size_t n = load_block(img, i, buf, img->blocks[i]);
        if (!n) err = "Image read failed";
        else if (hash_update(ctx, buf, n)) err = "SHA-256 failed";
    }
    free(buf);
    if (hash_end(ctx, err ? NULL : img->sha) && !err) err = "SHA-256 failed";
    if (!err && !same_size(img)) err = "Image changed";
    return err;
}

static const char *open_image(struct image *out, const char *path, uint64_t limit, int backup) {
    out->fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY);
    if (out->fd < 0) return "Cannot open image";
    const char *err = scan_image(out, limit, backup);
    if (err) {
        close(out->fd);
        out->fd = -1;
    }
    return err;
}

const char *image_open(struct image *out, const char *path, uint64_t max_size) {
    return open_image(out, path, max_size, 0);
}

const char *image_open_backup(struct image *out, const char *path, uint64_t exact_size) {
    return open_image(out, path, exact_size, 1);
}

/* SquashFS 4 has a 96-byte little-endian superblock. Check the log before
 * shifting: a valid block size is 4 KiB through 1 MiB, a power of two. */
static const char *check_super(const unsigned char *sb, uint64_t size) {
    uint16_t log;
    uint32_t block;
    uint64_t used;
    if (memcmp(sb, "hsqs", 4) || memcmp(sb + 28, "\004\0\0\0", 4)) return "Need SquashFS 4.0";
    if (memcmp(sb + 20, "\003\0", 2)) return "Need LZO compression";
    memcpy(&block, sb + 12, sizeof block);
    memcpy(&log, sb + 22, sizeof log);
    memcpy(&used, sb + 40, sizeof used);
    log = le16toh(log);
    used = le64toh(used);
    if (log < 12 || log > 20 || le32toh(block) != (1u << log)) return "Bad SquashFS blocks";
    if (used < 96 || used > size) return "Bad SquashFS size";
    return NULL;
}

const char *image_main_span(const unsigned char *block, uint32_t capacity, uint32_t *span) {
    const char *err = check_super(block, capacity);
    if (err) return err;
    uint64_t used;
    memcpy(&used, block + 40, sizeof used);
    *span = (le64toh(used) + BLOCK_SIZE_BYTES - 1) & ~(uint64_t)(BLOCK_SIZE_BYTES - 1);
    return NULL;
}

const char *image_check_header(const struct image *img) {
    if (img->size < 96) return "Short superblock";
    unsigned char *buf = malloc(BLOCK_SIZE_BYTES);
    if (!buf) return "Out of memory";
    const char *err = image_read_block(img, 0, buf);
    if (!err) err = check_super(buf, img->size);
    free(buf);
    return err;
}

/* Create a private alias, not a persistent /dev/loopN. Some stock systems
 * supply neither loop-control nor loop nodes. LOOP_SET_FD claims an unused
 * loop atomically; never clear a loop whose attachment was not ours. */
static int attach_loop(const struct image *img, const char *node) {
    int ctl = open("/dev/loop-control", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    int number = -1;
    if (ctl >= 0) {
        number = ioctl(ctl, LOOP_CTL_GET_FREE, 0);
        close(ctl);
    }
    for (int i = 0; i < (number < 0 ? 16 : 1); ++i) {
        dev_t dev = makedev(LOOP_MAJOR, number < 0 ? i : number);
        if (mknod(node, S_IFBLK | 0600, dev)) return -1;
        int fd = open(node, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd >= 0 && !ioctl(fd, LOOP_SET_FD, img->fd)) {
            struct loop_info64 info = {
                .lo_sizelimit = img->size,
                .lo_flags = LO_FLAGS_READ_ONLY | LO_FLAGS_AUTOCLEAR
            };
            if (!ioctl(fd, LOOP_SET_STATUS64, &info)) return fd;
            ioctl(fd, LOOP_CLR_FD, 0);
            close(fd);
            return -1;
        }
        if (fd >= 0) close(fd);
        if (unlink(node)) return -1;
    }
    return -1;
}

static int boot_file(const char *name, int executable) {
    struct stat st;
    return !stat(name, &st) && S_ISREG(st.st_mode) && st.st_size > 0 &&
           (st.st_mode & (executable ? 0111 : 0444));
}

/* Called with both root and cwd at the image root. stat follows BusyBox
 * links (including absolute links) without ever resolving into the host. */
static int check_boot_files(int recovery) {
    if (!boot_file("linuxrc", 1) || !boot_file("sbin/init", 1) ||
        !boot_file("etc/inittab", 0)) return 1;
    if (!recovery && boot_file("etc/init.d/S98FIIO_recovery", 1)) return 4;
    if (recovery && (!boot_file("usr/bin/recovery-ui", 1) ||
                     !boot_file("usr/bin/recovery", 1) ||
                     !boot_file("etc/fiio-recovery-stock", 1) ||
                     !boot_file("etc/init.d/S98FIIO_recovery", 1))) return 2;
    return 0;
}

static const char *inspect_mount(const char *root, int recovery) {
    pid_t pid = fork();
    if (pid < 0) return "Cannot start image check";
    if (!pid) {
        if (chroot(root) || chdir("/")) _exit(3);
        _exit(check_boot_files(recovery));
    }
    int status;
    pid_t done;
    do {
        done = waitpid(pid, &status, 0);
    } while (done < 0 && errno == EINTR);
    if (done == pid && WIFEXITED(status)) {
        switch (WEXITSTATUS(status)) {
        case 0: return NULL;
        case 1: return "Bad init or inittab";
        case 2: return "Bad recovery files";
        case 4: return "Recovery is not MainOS";
        }
    }
    return "Image probe failed";
}

static const char *probe_device(const char *node, const char *root, int recovery) {
    unsigned long flags = MS_RDONLY | MS_NODEV | MS_NOSUID | MS_NOEXEC;
    if (mount(node, root, "squashfs", flags, NULL)) return "Cannot mount image";
    const char *err = inspect_mount(root, recovery);
    return umount2(root, MNT_DETACH) ? "Cannot unmount image" : err;
}

const char *image_check_written_main(void) {
    char dir[] = "/dev/.disc-main-XXXXXX";
    if (!mkdtemp(dir)) return "Cannot stage boot check";
    const char *err = probe_device("/dev/mtdblock_bbt_ro2", dir, 0);
    if (rmdir(dir)) err = "Boot check cleanup failed";
    return err;
}

const char *image_check_boot(const struct image *img, int recovery) {
    const char *err = image_check_header(img);
    if (err) return err;

    /* Keep the mount inaccessible to other users even if its root is 0755.
     * Mount only the pinned fd, never re-open the selected pathname. */
    char dir[] = "/dev/.disc-check-XXXXXX";
    char root[sizeof dir + 5], node[sizeof dir + 5];
    if (!mkdtemp(dir)) return "Cannot stage image";
    snprintf(root, sizeof root, "%s/root", dir);
    snprintf(node, sizeof node, "%s/loop", dir);
    if (mkdir(root, 0700)) {
        rmdir(dir);
        return "Cannot stage mount";
    }
    int loop = attach_loop(img, node);
    if (loop < 0) err = "Cannot attach image";
    else {
        err = probe_device(node, root, recovery);
        close(loop); /* AUTOCLEAR releases the attachment on last close. */
    }
    if (unlink(node) && errno != ENOENT) err = "Loop cleanup failed";
    if (rmdir(root)) err = "Mount cleanup failed";
    if (rmdir(dir)) err = "Probe cleanup failed";
    if (!err && !same_size(img)) err = "Image changed";
    return err;
}
