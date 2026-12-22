#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include "installer.h"
#ifndef SDCR_BUILD
#include "recovery-id.h"
#endif

#define INPUT "update.zip"
#define PRODUCT "SNOWSKY_DISC"
#define VERSION_FILE "/etc/product_version/version.in"

/* Sync each applet diagnostic and include memory headroom for OOM reports. */
void dlog(const char *fmt, ...) {
    FILE *logf = installer_log();
    if (!logf) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(logf, "[%ld] ", (long)time(NULL));
    vfprintf(logf, fmt, ap);
    fputc('\n', logf);
    va_end(ap);
    FILE *mi = fopen("/proc/meminfo", "r");
    if (mi) {
        char line[128];
        while (fgets(line, sizeof line, mi)) {
            if (!strncmp(line, "MemTotal:", 9) || !strncmp(line, "MemFree:", 8) ||
                !strncmp(line, "MemAvailable:", 13)) fputs(line, logf);
        }
        fclose(mi);
    }
    fflush(logf);
    fsync(fileno(logf));
}

int current_version(struct versions *v) {
    FILE *f = fopen(VERSION_FILE, "r");
    if (!f) return 0;
    /* Only signed OTA downgrade protection needs the reported recovery
     * version. Custom MainOS builds may omit it or report a non-number. */
    char line[128], os[16];
    int ok = fscanf(f, "PRODUCT=" PRODUCT "\nMAIN_OS_VER=%6d\n", &v->main_os) == 1 &&
             fgets(line, sizeof line, f);
    v->recovery = -1;
    if (ok && !strncmp(line, "RECOVERY_OS_VER=", sizeof "RECOVERY_OS_VER=" - 1)) {
        int version;
        char extra;
        if (sscanf(line, "RECOVERY_OS_VER=%6d %c", &version, &extra) == 1 && version > 0)
            v->recovery = version;
        ok = fgets(line, sizeof line, f) != NULL;
    }
    fclose(f);
    return ok && sscanf(line, "OS_TYPE=%15s", os) == 1 && !strcmp(os, "MAIN_OS");
}

int check_file(const char *path) {
    const char *why;
    if (is_zip(path)) {
        struct versions target;
        why = verify_ota(path, &target);
        if (!why) printf("Verified OS %d and recovery %d\n", target.main_os, target.recovery);
    } else {
        struct image img;
        why = open_main_image(&img, path);
        if (!why) {
            why = image_check_boot(&img, 0);
            close(img.fd);
        }
        if (!why) {
            char sha[65];
            sha_text(img.sha, sha);
            printf("SquashFS boot files OK, SHA256 %s\n", sha);
        }
    }
    if (why) fprintf(stderr, "%s\n", why);
    return why != NULL;
}

/* The identity comes from the executable, never from a card-side manifest. */
const char *open_packaged_recovery(struct image *image, int preview) {
    const char *path = RECOVERY_IMG;
#ifndef SDCR_BUILD
    struct stat st;
    if (lstat(path, &st) || !S_ISREG(st.st_mode)) {
        path = CARD "/" RECOVERY_IMG;
        if (lstat(path, &st) || !S_ISREG(st.st_mode)) return "Missing " RECOVERY_IMG;
    }
#endif
    const char *reason = image_open(image, path, RECOV_MAX);
    if (reason) return reason;
    char sha[65];
    sha_text(image->sha, sha);
    if (strcmp(sha, PACKAGED_RECOVERY_SHA)) reason = "Wrong recovery image";
#ifdef SDCR_BUILD
    if (image->size != PACKAGED_RECOVERY_SIZE) reason = "Wrong recovery image";
#endif
    if (!reason && !preview) reason = image_check_boot(image, 1);
    if (reason) {
        close(image->fd);
        image->fd = -1;
    }
    return reason;
}

const char *find_ota(struct stat *source) {
    if (!lstat(INPUT, source) && S_ISREG(source->st_mode)) return INPUT;
    if (!lstat(CARD "/" INPUT, source) && S_ISREG(source->st_mode)) return CARD "/" INPUT;
    return NULL;
}

/* Don't silently leave a different upgrade selected or overwrite a work tree. */
const char *card_status(const struct stat *source) {
    struct stat card;
    struct statvfs space;
    if (stat(CARD, &card) || source->st_dev != card.st_dev || statvfs(CARD, &space)) return "Check SD card";
    if ((unsigned long long)space.f_bavail * space.f_frsize < 256ULL*1024*1024) return "Need 256 MiB free";
    DIR *dir = opendir(CARD);
    if (!dir) return "Cannot read card";
    const char *reason = NULL;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(dir);
        if (!e) {
            if (errno) reason = "Cannot read card";
            break;
        }
        const char *s = e->d_name;
        const char *ext = strrchr(s, '.');
        if (!strcasecmp(s, PRODUCT "_update_images") ||
            (ext && !strcasecmp(ext, ".zip") && !strncasecmp(s, PRODUCT, sizeof PRODUCT - 1))) {
            reason = "Existing OTA on card";
            break;
        }
    }
    closedir(dir);
    return reason;
}

const char *stage_ota(const char *path, const struct stat *source, int version) {
    struct stat last;
    if (lstat(path, &last) || source->st_dev != last.st_dev || source->st_ino != last.st_ino ||
        source->st_size != last.st_size || source->st_mtime != last.st_mtime || source->st_ctime != last.st_ctime)
        return "Package changed";
    const char *reason = card_status(source);
    if (reason) return reason;
    char dest[96];
    snprintf(dest, sizeof dest, CARD "/" PRODUCT "_update_v%d.zip", version);
    if (rename(path, dest)) return "Cannot move ZIP";
    sync();
    return NULL;
}
