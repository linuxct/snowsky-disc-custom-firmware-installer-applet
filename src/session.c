#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "device.h"
#include "nand.h"
#include "session.h"
#include "backup.h"
#ifdef SDCR_BUILD
#include "spl-read.h"
#endif

#define REQUEST STATE_DIR "/.disc-install"

/* Same ABI on both sides. A torn or unknown request is never an instruction
 * to flash, and the card cannot substitute a different selection on reboot. */
struct request {
    char magic[8];
    uint64_t size;
    unsigned char sha[SHA_LEN];
    char path[REQUEST_PATH_BYTES];
    uint32_t state;
    uint32_t backup_size;
    unsigned char backup_sha[SHA_LEN];
    unsigned char checksum[SHA_LEN];
};

FILE *installer_log(void) {
    static FILE *log;
    if (!log) {
        log = fopen(CARD "/disc-install.log", "a");
        if (!log) log = fopen("/tmp/disc-install.log", "a");
        if (log) setvbuf(log, NULL, _IONBF, 0);
    }
    return log;
}

/* Optional single-file sha256sum output. A checksum on the same card can
 * catch copy errors, not establish publisher identity. */
static const char *check_checksum(const char *path, const unsigned char digest[SHA_LEN]) {
    char sidecar[PATH_MAX];
    int n = snprintf(sidecar, sizeof sidecar, "%s.sha256", path);
    if (n < 0 || (size_t)n >= sizeof sidecar) return "Checksum path too long";
    int fd = open(sidecar, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY);
    if (fd < 0) return errno == ENOENT ? NULL : "Cannot open checksum";
    struct stat st;
    char line[64 + 2 + 2 + NAME_MAX + 3];
    int ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size >= 64 &&
             st.st_size < (off_t)sizeof line && read(fd, line, sizeof line) == st.st_size;
    close(fd);
    if (!ok || memchr(line, 0, st.st_size)) return "Invalid checksum file";
    size_t len = st.st_size;
    if (line[len - 1] == '\n') --len;
    if (line[len - 1] == '\r') --len;
    line[len] = 0;
    if (len != 64) {
        if (len <= 66 || line[64] != ' ' || (line[65] != ' ' && line[65] != '*'))
            return "Invalid checksum file";
        const char *name = line + 66, *base = strrchr(path, '/');
        if (!strncmp(name, "./", 2)) name += 2;
        if (strcmp(name, base ? base + 1 : path)) return "Wrong checksum filename";
    }
    char sha[65];
    sha_text(digest, sha);
    return strncasecmp(line, sha, 64) ? "Image SHA-256 mismatch" : NULL;
}

const char *open_main_image(struct image *img, const char *path) {
    const char *err = image_open(img, path, MAIN_MAX);
    if (err) return err;
    err = check_checksum(path, img->sha);
    if (err) {
        close(img->fd);
        img->fd = -1;
    }
    return err;
}

static int flush_dir(const char *path) {
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    int rc = fsync(fd);
    if (!rc) rc = syncfs(fd);
    close(fd);
    return rc;
}

static int durable_close(int fd) {
    int rc = fsync(fd);
    return close(fd) || rc;
}

static int matches_sha(const unsigned char digest[SHA_LEN], const char *expected) {
    char sha[65];
    sha_text(digest, sha);
    return !strcmp(sha, expected);
}

/* The previous app's whole-partition dumps are eligible only if the stock
 * prefix matches. Never restore unused NAND blocks, OOB or a physical map. */
static const char *open_stock(struct image *img, const char *path) {
    const char *err = image_open_backup(img, path, STOCK_SIZE);
    if (err) return err;
    if (matches_sha(img->sha, STOCK_SHA)) return NULL;
    close(img->fd);
    return "Wrong stock Recovery";
}

static const char *find_stock(char relative[BACKUP_PATH]) {
    if (!backup_find(BACKUP_RECOVERY, ".mtd", STOCK_SHA, relative)) return NULL;
    return backup_find(BACKUP_RECOVERY, ".squashfs", STOCK_SHA, relative);
}

int stock_backup_available(void) {
    char relative[BACKUP_PATH];
#ifdef SDCR_BUILD
    if (backup_find(BACKUP_RECOVERY_KERNEL, ".bin", STOCK_KERNEL_SHA, relative)) return 0;
#endif
    if (!find_stock(relative)) return 1;
    struct image legacy;
    if (open_stock(&legacy, BACKUP)) return 0;
    return !close(legacy.fd);
}

static const char *open_saved_stock(struct image *img) {
    char relative[BACKUP_PATH];
    if (find_stock(relative)) return open_stock(img, BACKUP);
    const char *err = backup_open(img, BACKUP_RECOVERY, relative);
    if (err) return err;
    if (img->size == STOCK_SIZE && matches_sha(img->sha, STOCK_SHA)) return NULL;
    close(img->fd);
    return "Wrong stock Recovery";
}

struct nand_copy {
    struct nand *target;
    uint64_t size;
};

static const char *copy_nand(int fd, void *ctx) {
    struct nand_copy *copy = ctx;
    return nand_backup(copy->target, fd, copy->size);
}

static const char *save_copy(struct nand *target, enum backup_target part, const char *ext,
                             uint64_t size, const unsigned char digest[SHA_LEN]) {
    struct nand_copy copy = {target, size};
    return backup_save(part, ext, size, digest, copy_nand, &copy, NULL);
}

static const char *preserve_stock(struct nand *target) {
    char relative[BACKUP_PATH];
    if (!find_stock(relative)) return NULL;

    /* Unknown Recovery images may be replaced, but never saved as stock. */
    unsigned char digest[SHA_LEN];
    const char *err = nand_backup_digest(target, STOCK_SIZE, digest);
    if (err) return err;
    int stock = matches_sha(digest, STOCK_SHA);
    FILE *log = installer_log();
    if (log) {
        char sha[65];
        sha_text(digest, sha);
        fprintf(log, "Backup mtd4: installed_sha256=%s stock=%s\n", sha, stock ? "yes" : "no");
    }
    if (!stock) return NULL;
    return save_copy(target, BACKUP_RECOVERY, ".mtd", STOCK_SIZE, digest);
}

static const char *open_snapshot(const struct request *req, struct image *img) {
    char hex[65], relative[BACKUP_PATH];
    sha_text(req->backup_sha, hex);
    /* Read old digest-named snapshots only for an already pinned rollback. */
    if (backup_find(BACKUP_MAIN, ".squashfs", hex, relative))
        snprintf(relative, sizeof relative, "mainos-backups/%s.squashfs", hex);
    const char *err = backup_open(img, BACKUP_MAIN, relative);
    if (err) return err;
    if (img->size == req->backup_size && !memcmp(img->sha, req->backup_sha, SHA_LEN)) return NULL;
    close(img->fd);
    return "OS backup SHA mismatch";
}

static const char *backup_main(struct nand *target, struct request *req) {
    const char *err = nand_main_size(target, &req->backup_size);
    if (!err) err = nand_backup_digest(target, req->backup_size, req->backup_sha);
    if (err) return err;
    char hex[65], relative[BACKUP_PATH];
    sha_text(req->backup_sha, hex);
    if (!backup_find(BACKUP_MAIN, ".squashfs", hex, relative)) return NULL;
    return save_copy(target, BACKUP_MAIN, ".squashfs", req->backup_size, req->backup_sha);
}

static int valid_path(const char *rel) {
    const char *base = rel;
    if (!strncmp(rel, APP_FOLDER "/", sizeof APP_FOLDER)) base += sizeof APP_FOLDER;
    if (!*base || *base == '.' || strchr(base, '/') || strchr(base, '\\') ||
        !strcasecmp(base, RECOVERY_IMG)) return 0;
    const char *ext = strrchr(base, '.');
    return ext && !strcasecmp(ext, ".squashfs");
}

static const char *make_request(struct request *req, const char *source, const struct image *img) {
    memset(req, 0, sizeof *req);
    memcpy(req->magic, "DISC-v2", 8);
    req->state = READY;
    req->size = img->size;
    memcpy(req->sha, img->sha, SHA_LEN);
    const char *base = strrchr(source, '/');
    base = base ? base + 1 : source;
    int n = snprintf(req->path, sizeof req->path, "%s%s",
                     !strncmp(source, CARD "/", sizeof CARD) ? "" : APP_FOLDER "/", base);
    if (n < 0 || (size_t)n >= sizeof req->path || !valid_path(req->path))
        return "Invalid card path";
    char path[sizeof CARD + sizeof req->path];
    snprintf(path, sizeof path, CARD "/%s", req->path);
    struct stat selected, staged, card;
    if (fstat(img->fd, &selected) || lstat(path, &staged) || stat(CARD, &card) ||
        !S_ISREG(staged.st_mode) || selected.st_dev != card.st_dev ||
        staged.st_dev != selected.st_dev || staged.st_ino != selected.st_ino ||
        staged.st_size != (off_t)img->size) return "Selected file changed";
    return NULL;
}

static int digest_request(const struct request *req, size_t length, unsigned char sha[SHA_LEN]) {
    hash_ctx *hash = hash_begin();
    if (!hash) return -1;
    if (hash_update(hash, req, length)) {
        hash_end(hash, NULL);
        return -1;
    }
    return hash_end(hash, sha);
}

static enum install_state read_request(struct request *req) {
    int fd = open(REQUEST, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? NO_REQUEST : INVALID_REQUEST;
    struct stat st;
    /* v1 ended after state, a 32-byte checksum and four alignment bytes.
     * A legacy RUNNING install may already have destroyed its old OS. */
    enum { V1_SIZE = 248 };
    int ok = !fstat(fd, &st) && S_ISREG(st.st_mode) &&
             (st.st_size == sizeof *req || st.st_size == V1_SIZE) &&
             read(fd, req, sizeof *req) == st.st_size;
    close(fd);
    if (!ok) return INVALID_REQUEST;
    int legacy = st.st_size == V1_SIZE;
    size_t length = legacy ? offsetof(struct request, backup_size) : offsetof(struct request, checksum);
    unsigned char sha[SHA_LEN];
    if (memcmp(req->magic, legacy ? "DISC-v1" : "DISC-v2", 8) ||
        req->size == 0 || req->size > MAIN_MAX ||
        !memchr(req->path, 0, sizeof req->path) || !valid_path(req->path) ||
        (req->state != READY && req->state != CHECKING && req->state != RUNNING) ||
        digest_request(req, length, sha) ||
        memcmp(sha, (unsigned char *)req + length, SHA_LEN)) return INVALID_REQUEST;
    if (legacy) {
        memcpy(req->magic, "DISC-v2", 8);
        memset((unsigned char *)req + length, 0, sizeof *req - length);
    }
    if (req->backup_size && (req->state != RUNNING || req->backup_size % BLOCK_SIZE_BYTES ||
                             req->backup_size > MAX_BLOCKS * BLOCK_SIZE_BYTES)) return INVALID_REQUEST;
    return req->state;
}

enum install_state install_state(void) {
    struct request req;
    return read_request(&req);
}

int main_backup_sha(unsigned char sha[SHA_LEN]) {
    struct request req;
    if (read_request(&req) != RUNNING || !req.backup_size) return 0;
    memcpy(sha, req.backup_sha, SHA_LEN);
    return 1;
}

static const char *publish_request(struct request *req) {
    if (digest_request(req, offsetof(struct request, checksum), req->checksum))
        return "Cannot hash request";
    char tmp[] = REQUEST ".XXXXXX";
    int fd = mkstemp(tmp);
    if (fd < 0) return "Cannot stage install";
    ssize_t n = write(fd, req, sizeof *req);
    if (durable_close(fd) || n != sizeof *req || rename(tmp, REQUEST)) {
        unlink(tmp);
        return "Cannot save request";
    }
    struct request stored;
    if (flush_dir(STATE_DIR) || read_request(&stored) != req->state ||
        memcmp(&stored, req, sizeof stored)) return "Request readback failed";
    return NULL;
}

static const char *clear_request(void) {
    if (unlink(REQUEST) && errno != ENOENT) return "Cannot clear request";
    return flush_dir(STATE_DIR) ? "Cannot sync userdata" : NULL;
}

#ifdef SDCR_BUILD
static const char *save_boot_copy(int fd, void *bytes) {
    return write(fd, bytes, SPL_BYTES) == SPL_BYTES ? NULL : "Cannot save SPL backup";
}

const char *export_spl(char *relative) {
    const char *err = device_lock(0);
    if (err) return err;
    unsigned char *bytes, sha[SHA_LEN];
    if (install_state() != NO_REQUEST) err = "Install pending or unreadable";
    if (!err) err = check_power();
    if (!err) err = nand_read_spl(&bytes, installer_log());
    if (!err && install_state() != NO_REQUEST) err = "Install pending or unreadable";
    if (!err && hash_block(bytes, SPL_BYTES, sha)) err = "Cannot hash SPL";
    if (!err) err = backup_save(BACKUP_SPL, ".bin", SPL_BYTES, sha, save_boot_copy, bytes, relative);
    device_unlock();
    return err;
}

/* MainOS holds the lock. Never turn a standalone boot into an automatic
 * install, or replace Recovery while it may be the only bootable slot. */
static const char *require_idle(struct nand *ota) {
    if (install_state() != NO_REQUEST) return "Install pending or unreadable";
    return nand_require_main(ota);
}

static const char *installed_sdcr(int boot) {
    const char *err = device_lock(0);
    if (err) return err;
    struct nand *ota = NULL, *target = NULL, *kernel = NULL;
    FILE *log = installer_log();
    err = boot ? nand_open(&ota, PART_OTA, log) : nand_open_readonly(&ota, PART_OTA, log);
    if (!err) err = require_idle(ota);
    if (!err) err = nand_open_readonly(&target, PART_RECOVERY, log);
    if (!err) err = nand_open_readonly(&kernel, PART_RECOVERY_KERNEL, log);
    unsigned char digest[SHA_LEN];
    if (!err) err = nand_backup_digest(target, PACKAGED_RECOVERY_SIZE, digest);
    if (!err && !matches_sha(digest, PACKAGED_RECOVERY_SHA)) err = "Recovery SHA-256 mismatch";
    if (!err) err = nand_backup_digest(kernel, PACKAGED_KERNEL_SIZE, digest);
    if (!err && !matches_sha(digest, PACKAGED_KERNEL_SHA)) err = "Recovery kernel mismatch";
    if (!err && boot) err = check_power();
    if (!err) err = require_idle(ota);
    if (!err && boot) err = nand_flag(ota, 1);
    nand_close(kernel);
    nand_close(target);
    nand_close(ota);
    device_unlock();
    return err;
}

const char *check_sdcr(void) {
    return installed_sdcr(0);
}

const char *boot_sdcr(void) {
    return installed_sdcr(1);
}

static const char *preserve_kernel(struct nand *kernel, const unsigned char installed[SHA_LEN]) {
    int stock = matches_sha(installed, STOCK_KERNEL_SHA);
    FILE *log = installer_log();
    if (log) {
        char sha[65];
        sha_text(installed, sha);
        fprintf(log, "Backup mtd3: installed_sha256=%s stock=%s\n", sha, stock ? "yes" : "no");
    }
    if (!stock) return NULL;
    char relative[BACKUP_PATH];
    if (!backup_find(BACKUP_RECOVERY_KERNEL, ".bin", STOCK_KERNEL_SHA, relative)) return NULL;
    return save_copy(kernel, BACKUP_RECOVERY_KERNEL, ".bin", PACKAGED_KERNEL_SIZE, installed);
}

/* Both same-length kernels are pinned to this OTA. A sidecar alone is
 * never authorization, even if the backup changed since the menu opened. */
static const char *open_kernel(struct image *image, int restore) {
    const char *err;
    if (restore) {
        char relative[BACKUP_PATH];
        if (backup_find(BACKUP_RECOVERY_KERNEL, ".bin", STOCK_KERNEL_SHA, relative))
            return "Need stock kernel backup";
        err = backup_open(image, BACKUP_RECOVERY_KERNEL, relative);
    } else {
        err = image_open(image, RECOVERY_KERNEL_IMG, PACKAGED_KERNEL_SIZE);
    }
    if (err) return err;
    if (image->size == PACKAGED_KERNEL_SIZE &&
        matches_sha(image->sha, restore ? STOCK_KERNEL_SHA : PACKAGED_KERNEL_SHA)) return NULL;
    close(image->fd);
    return "Wrong Recovery kernel";
}
#endif

/* MainOS holds the lock. Only a new install needs a stock backup. */
static const char *replace_recovery(const struct image *recovery, struct nand *ota, int restore) {
    struct nand *target = NULL;
#ifdef SDCR_BUILD
    const char *err = require_idle(ota);
    if (err) return err;
    if (recovery->size != (restore ? STOCK_SIZE : PACKAGED_RECOVERY_SIZE) ||
        !matches_sha(recovery->sha, restore ? STOCK_SHA : PACKAGED_RECOVERY_SHA))
        return "Wrong Recovery filesystem";
    struct image image;
    err = open_kernel(&image, restore);
    if (err) return err;
    struct nand *kernel = NULL;
    unsigned char installed[SHA_LEN];
    err = nand_open(&kernel, PART_RECOVERY_KERNEL, installer_log());
    /* Prove capacity, bad-block map and both read paths before either
     * erase. A readable partial write is repairable by the same action. */
    if (!err) err = nand_backup_digest(kernel, image.size, installed);
#else
    (void)ota;
    const char *err = NULL;
#endif
    if (!err) err = nand_open(&target, PART_RECOVERY, installer_log());
    if (!err) err = nand_fits(target, recovery->size);
    if (!err && !restore) err = preserve_stock(target);
#ifdef SDCR_BUILD
    if (!err && !restore) err = preserve_kernel(kernel, installed);
    if (!err) err = require_idle(ota);
#else
    if (!err) err = clear_request();
#endif
    if (!err) err = check_power();
    if (!err) err = nand_flash(target, recovery, NULL, NULL);
#ifdef SDCR_BUILD
    /* Ignore unused bytes beyond the uImage, even in its last eraseblock.
     * A matching boot stream must not be rewritten merely to normalize padding. */
    if (!err && memcmp(installed, image.sha, SHA_LEN)) {
        err = require_idle(ota);
        if (!err) err = check_power();
        if (!err) err = nand_flash(kernel, &image, NULL, NULL);
    }
    nand_close(kernel);
    close(image.fd);
#endif
    nand_close(target);
    return err;
}

const char *reinstall_recovery(const struct image *recovery) {
    const char *err = device_lock(0);
    if (err) return err;
    struct nand *ota = NULL;
    err = check_power();
#ifdef SDCR_BUILD
    if (!err) err = nand_open_readonly(&ota, PART_OTA, installer_log());
#endif
    if (!err) err = replace_recovery(recovery, ota, 0);
    nand_close(ota);
    device_unlock();
    return err;
}

const char *prepare_install(const char *source, const struct image *payload,
                            const struct image *recovery) {
    struct request req;
    struct nand *ota = NULL;
    const char *err = device_lock(0);
    if (err) return err;
    err = make_request(&req, source, payload);
    if (!err) err = check_power();
    if (!err) err = nand_preflight_main(payload->size);
    if (!err) err = nand_open(&ota, PART_OTA, installer_log());
    if (!err) err = replace_recovery(recovery, ota, 0);
    if (!err) err = make_request(&req, source, payload);
    if (!err) err = check_power();
#ifdef SDCR_BUILD
    if (!err) err = require_idle(ota);
#endif
    if (!err) {
        err = publish_request(&req);
        if (!err) err = nand_flag(ota, 1);
        if (err && clear_request()) err = "Check pending install";
    }
    nand_close(ota);
    device_unlock();
    return err;
}

const char *restore_recovery(void) {
    struct image img;
    struct nand *ota = NULL;
    const char *err = device_lock(0);
    if (err) return err;
    err = open_saved_stock(&img);
    if (!err) {
#ifdef SDCR_BUILD
        err = nand_open_readonly(&ota, PART_OTA, installer_log());
#else
        err = nand_open(&ota, PART_OTA, installer_log());
#endif
        if (!err) err = replace_recovery(&img, ota, 1);
#ifndef SDCR_BUILD
        if (!err) err = check_power();
        if (!err) err = nand_flag(ota, 0);
#endif
        close(img.fd);
    }
    nand_close(ota);
    device_unlock();
    return err;
}

/* Recovery holds the device lock. Never switch to a possibly partial MainOS,
 * including after a retry that failed earlier than the original attempt. */
const char *cancel_install(void) {
    enum install_state state = install_state();
    if (state != CHECKING && state != READY) return "Cannot confirm safe return";
    struct nand *ota = NULL;
    const char *err = nand_open(&ota, PART_OTA, stderr);
    if (!err) err = check_power();
    if (!err) err = nand_flag(ota, 0);
    if (!err) err = clear_request();
    nand_close(ota);
    return err;
}

/* Even a failed erase can have changed NAND. Persist and read back RUNNING
 * before issuing it, including on retries after an uncertain earlier sync. */
static const char *begin_main_erase(void *context) {
    struct request *req = context;
    const char *err = check_power();
    if (err) return err;
    req->state = RUNNING;
    err = publish_request(req);
    fprintf(stderr, "MainOS first erase checkpoint: %s\n", err ? err : "RUNNING persisted");
    return err;
}

/* Recovery holds device_lock(1) throughout. A replacement never changes
 * the original durable request: after interruption, consent is needed again. */
const char *install_main(struct retry_image *retry, const char *(*mount_card)(void)) {
    struct request req;
    enum install_state state = read_request(&req);
    int restore = retry && retry->action == RESTORE_PREVIOUS;
    if (restore && (state != RUNNING || !req.backup_size ||
                    memcmp(retry->sha, req.backup_sha, SHA_LEN))) return "Restore not armed";
    if (state == READY) {
        req.state = CHECKING;
        const char *err = publish_request(&req);
        if (err) return err;
    } else if (!retry || (state != CHECKING && state != RUNNING)) {
        return "No armed install";
    }
    const char *err = mount_card();
    if (err) return err;
    fprintf(stderr, "MainOS: state=%s action=%s pinned_bytes=%llu backup_bytes=%u\n",
            state == RUNNING ? "running" : state == CHECKING ? "checking" : "ready",
            restore ? "restore" : !retry ? "install" :
            retry->action == APPROVED_REPLACEMENT ? "replacement" : "retry",
            (unsigned long long)req.size, req.backup_size);
    int replacement = 0;
    if (state == RUNNING && !restore) {
        struct stat st;
        if (!lstat(CARD "/" RETRY_IMG, &st)) {
            if (!S_ISREG(st.st_mode)) return "Invalid retry file";
            replacement = 1;
        } else if (errno != ENOENT || retry->action == APPROVED_REPLACEMENT) {
            return "Cannot find " RETRY_IMG;
        }
    }
    struct image img;
    if (restore) {
        fprintf(stderr, "Restoring previous MainOS\n");
        err = open_snapshot(&req, &img);
    } else {
        char path[sizeof CARD + sizeof req.path];
        snprintf(path, sizeof path, CARD "/%s", replacement ? RETRY_IMG : req.path);
        fprintf(stderr, "Checking %s\n", path);
        err = open_main_image(&img, path);
    }
    if (err) return err;
    int changed = !restore && (img.size != req.size || memcmp(img.sha, req.sha, SHA_LEN));
    if (changed && !replacement) err = "Image changed on SD";
    if (!err && !restore) err = image_check_header(&img);
    if (!err && replacement && retry->action == APPROVED_REPLACEMENT &&
        memcmp(img.sha, retry->sha, SHA_LEN)) err = "Retry image changed";
    struct nand *target = NULL, *ota = NULL;
    if (!err) err = nand_open(&ota, PART_OTA, stderr);
    if (!err) err = nand_open(&target, PART_MAIN, stderr);
    if (!err) err = nand_fits(target, img.size);
    if (!err) err = check_power();
    if (!err && replacement && changed && retry->action != APPROVED_REPLACEMENT) {
        memcpy(retry->sha, img.sha, SHA_LEN);
        retry->action = REVIEW_REPLACEMENT;
        err = "New image needs approval";
    }
    /* Never snapshot a potentially partial OS. Persist the verified backup
     * identity together with RUNNING in the first-erase checkpoint. */
    if (!err && state != RUNNING) err = backup_main(target, &req);
    if (!err) err = nand_flash(target, &img, begin_main_erase, &req);
    nand_close(target);
    /* Restores and replacements must also pass the boot-file probe on
     * the installed device, after releasing the exclusive NAND handle. */
    if (!err && (restore || changed)) err = image_check_written_main();
    if (!err) err = check_power();
    if (!err) err = nand_flag(ota, 0);
    if (!err) err = clear_request();
    nand_close(ota);
    close(img.fd);
    return err;
}

int is_zip(const char *path) {
    char magic[4];
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return 0;
    int zip = read(fd, magic, 4) == 4 && !memcmp(magic, "PK\003\004", 4);
    close(fd);
    return zip;
}
