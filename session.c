#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "session.h"
#include "squash.h"

/* The mtd helpers are FiiO's own /etc/ota_bin/ota_utils.sh (present in both
 * MainOS and recovery). We source it and call mtd_name_to_dev / mtd_write_str
 * rather than reimplementing the NAND ioctls. */
#define OTA_UTILS "/etc/ota_bin/ota_utils.sh"
#define FLAG_MAIN "ota:kernel"

/* Resolve an mtd partition label (e.g. "rootfs2") to /dev/mtdN. */
static const char *resolve_dev(const char *label, char *out, size_t out_len) {
    char cmd[256];
    snprintf(cmd, sizeof cmd, ". %s >/dev/null 2>&1; mtd_name_to_dev %s", OTA_UTILS, label);
    FILE *p = popen(cmd, "r");
    if (!p) return "Cannot run mtd helper";
    if (!fgets(out, (int)out_len, p)) { pclose(p); return "Empty mtd helper"; }
    int rc = pclose(p);
    if (rc != 0) return "mtd label not found";
    size_t n = strlen(out);
    if (n && out[n - 1] == '\n') out[n - 1] = 0;
    if (strncmp(out, "/dev/mtd", 8)) return "Bad mtd dev";
    return NULL;
}

/* Write a 256-byte, space-padded boot flag string to the ota partition, the
 * same way FiiO's mtd_write_str does (flash_erase + printf | nandwrite). */
static const char *write_flag(const char *value) {
    char cmd[512];
    snprintf(cmd, sizeof cmd,
             ". %s >/dev/null 2>&1; mtd_write_str ota %s", OTA_UTILS, value);
    int rc = system(cmd);
    if (rc != 0) return "Cannot write boot flag";
    return NULL;
}

const char *inspect_image(const char *path, long long max_bytes, char digest[21]) {
    return squashfs_check(path, max_bytes, digest);
}

/* Dump an mtd partition whole to a backup file. Uses nanddump (already part of
 * the device toolchain, same as the recovery readback verify). If the backup
 * file already exists it is kept untouched, so the earliest (stock) recovery
 * backup survives re-installs. Returns NULL on success, else a short reason. */
const char *backup_partition(const char *label, const char *backup_path) {
    struct stat st;
    if (!stat(backup_path, &st)) return NULL; /* already backed up; keep it */
    fprintf(stderr, "[backup] start label=%s path=%s\n", label, backup_path); fflush(stderr);
    char dev[32];
    const char *err = resolve_dev(label, dev, sizeof dev);
    if (err) { fprintf(stderr, "[backup] resolve_dev failed: %s\n", err); fflush(stderr); return err; }
    fprintf(stderr, "[backup] dev=%s\n", dev); fflush(stderr);
    /* Partition size from sysfs, e.g. /sys/class/mtd/mtd4/size. */
    char base[32];
    snprintf(base, sizeof base, "/sys/class/mtd/%s/size", dev + strlen("/dev/"));
    int fd = open(base, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { fprintf(stderr, "[backup] cannot open %s\n", base); fflush(stderr); return "Cannot read mtd size"; }
    char buf[32] = {0};
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) { fprintf(stderr, "[backup] empty size\n"); fflush(stderr); return "Empty mtd size"; }
    long long size = atoll(buf);
    if (size <= 0) { fprintf(stderr, "[backup] bad size\n"); fflush(stderr); return "Bad mtd size"; }
    fprintf(stderr, "[backup] size=%lld running nanddump\n", size); fflush(stderr);
    char cmd[512];
    snprintf(cmd, sizeof cmd, "nanddump -a -f %s %s && sync", backup_path, dev);
    int rc = system(cmd);
    fprintf(stderr, "[backup] nanddump rc=%d\n", rc); fflush(stderr);
    if (rc != 0) return "Backup dump failed";
    if (stat(backup_path, &st) || !S_ISREG(st.st_mode) || st.st_size < size) {
        fprintf(stderr, "[backup] incomplete\n"); fflush(stderr);
        unlink(backup_path);
        return "Backup incomplete";
    }
    fprintf(stderr, "[backup] done size=%lld\n", (long long)st.st_size); fflush(stderr);
    return NULL;
}

const char *flash_and_boot(const char *image, const char *label, const char *flag) {
    char dev[32];
    const char *err = resolve_dev(label, dev, sizeof dev);
    if (err) { fprintf(stderr, "[flash] resolve_dev failed: %s\n", err); fflush(stderr); return err; }
    long long size = 0;
    struct stat st;
    if (stat(image, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0) { fprintf(stderr, "[flash] bad image\n"); fflush(stderr); return "Bad image"; }
    size = st.st_size;
    fprintf(stderr, "[flash] dev=%s size=%lld erase+write\n", dev, size); fflush(stderr);
    char cmd[1024];
    /* Erase, then write the image, mirroring FiiO's ota_update_rootfs flow. */
    snprintf(cmd, sizeof cmd,
             ". %s >/dev/null 2>&1; flash_erase %s 0 0 && "
             "nandwrite -m -p --input-size=%lld %s %s && sync",
             OTA_UTILS, dev, size, dev, image);
    int rc = system(cmd);
    fprintf(stderr, "[flash] erase+write rc=%d\n", rc); fflush(stderr);
    if (rc != 0) return "Flash write failed";
    err = write_flag(flag);
    fprintf(stderr, "[flash] write_flag rc=%s\n", err ? err : "ok"); fflush(stderr);
    if (err) return err;
    sync();
    return NULL;
}

/* Restore the stock recovery: erase rootfs2 and write back the raw mtd dump
 * saved by backup_partition, then flip the boot flag to MainOS. The dump is a
 * whole-partition image (nanddump -a), so it is written with --input-size to
 * cover the full partition. Returns NULL on success, else a short reason. */
const char *restore_recovery(const char *backup_path) {
    struct stat st;
    if (stat(backup_path, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0)
        return "No recovery backup";
    char dev[32];
    const char *err = resolve_dev("rootfs2", dev, sizeof dev);
    if (err) { fprintf(stderr, "[restore] resolve_dev failed: %s\n", err); fflush(stderr); return err; }
    fprintf(stderr, "[restore] dev=%s size=%lld erase+write\n", dev, (long long)st.st_size); fflush(stderr);
    char cmd[1024];
    snprintf(cmd, sizeof cmd,
             ". %s >/dev/null 2>&1; flash_erase %s 0 0 && "
             "nandwrite -m -p --input-size=%lld %s %s && sync",
             OTA_UTILS, dev, (long long)st.st_size, dev, backup_path);
    int rc = system(cmd);
    fprintf(stderr, "[restore] erase+write rc=%d\n", rc); fflush(stderr);
    if (rc != 0) return "Restore write failed";
    err = write_flag(FLAG_MAIN);
    fprintf(stderr, "[restore] write_flag rc=%s\n", err ? err : "ok"); fflush(stderr);
    if (err) return err;
    sync();
    return NULL;
}

int is_zip(const char *path) {
    char magic[4];
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return 0;
    int zip = read(fd, magic, 4) == 4 && !memcmp(magic, "PK\003\004", 4);
    close(fd);
    return zip;
}
