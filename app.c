#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include "../snowsky-disc-sdk/include/disc_hw.h"
#include "ui.h"
#include "verify.h"
#include "session.h"
#include "recovery-id.h"

#define INPUT "update.zip"
#define PRODUCT "SNOWSKY_DISC"
#define VERSION_FILE "/etc/product_version/version.in"

/* Candidates offered for installation: plain *.squashfs MainOS images found
 * in the app folder (cwd) or at the SD-card root. The recovery image is not a
 * MainOS payload, so it is never offered. */
#define MAX_CANDIDATES 16
#define NAME_MAX_LEN MARQUEE_CHARS

typedef struct {
    char path[280];    /* full path used for the flash (dir + 255-byte name + slack) */
    char name[NAME_MAX_LEN]; /* basename shown on screen */
    int from_card;     /* 1 if found at the card root, 0 if in the app folder */
} candidate_t;
static candidate_t g_cand[MAX_CANDIDATES];
static int g_ncand;

/* Add one candidate if it is a regular *.squashfs file that is not the
 * recovery image. Directory prefix is prepended to build the full path.
 * Names at least as long as the display buffer are skipped, so the compiler
 * can prove neither snprintf truncates. */
static void add_candidate(const char *dir, const char *base, int from_card) {
    if (g_ncand >= MAX_CANDIDATES) return;
    size_t baselen = strlen(base);
    if (baselen >= NAME_MAX_LEN) return; /* too long to display safely */
    const char *ext = strrchr(base, '.');
    if (!ext || strcasecmp(ext, ".squashfs")) return;
    if (!strcasecmp(base, RECOVERY_IMG) || (from_card && !strcasecmp(base, RETRY_IMG))) return;
    int n = g_ncand;
    /* dir is "." or CARD ("/tmp/sdcard"); base is < NAME_MAX_LEN. Both fit. */
    snprintf(g_cand[n].path, sizeof g_cand[n].path, "%s/%s", dir, base);
    /* The SDK's marquee expects one ASCII glyph per byte. Keep the actual
     * path untouched, including any bytes the display can't represent. */
    for (size_t i = 0; i < baselen; ++i)
        g_cand[n].name[i] = (unsigned char)base[i] < 128 ? base[i] : '?';
    g_cand[n].name[baselen] = '\0';
    g_cand[n].from_card = from_card;
    g_ncand++;
}

/* Scan the app folder (cwd) and the SD-card root for installable squashfs
 * images. Results are sorted by name so the order is deterministic across
 * runs. Returns the number of candidates found. */
static int scan_candidates(void) {
    g_ncand = 0;
    const char *dirs[2] = { ".", CARD };
    for (int d = 0; d < 2; ++d) {
        DIR *dir = opendir(dirs[d]);
        if (!dir) continue;
        struct dirent *e;
        while ((e = readdir(dir))) {
            if (e->d_name[0] == '.') continue;
            add_candidate(dirs[d], e->d_name, d == 1);
        }
        closedir(dir);
    }
    /* Deterministic order: sort by display name. */
    for (int i = 1; i < g_ncand; ++i)
        for (int j = i; j > 0 && strcmp(g_cand[j - 1].name, g_cand[j].name) > 0; --j) {
            candidate_t tmp = g_cand[j];
            g_cand[j] = g_cand[j - 1];
            g_cand[j - 1] = tmp;
        }
    return g_ncand;
}

/* Sync each applet diagnostic and include memory headroom for OOM reports. */
static const char *LAST_STEP = "start";
static void dlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void dlog(const char *fmt, ...) {
    FILE *logf = installer_log();
    if (!logf) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(logf, "[%ld] ", (long)time(NULL));
    vfprintf(logf, fmt, ap);
    fputc('\n', logf);
    va_end(ap);
    /* Also dump current memory headroom. */
    FILE *mi = fopen("/proc/meminfo", "r");
    if (mi) {
        char line[128];
        while (fgets(line, sizeof line, mi)) {
            if (!strncmp(line, "MemTotal:", 9) || !strncmp(line, "MemFree:", 8) ||
                !strncmp(line, "MemAvailable:", 13)) {
                fputs(line, logf);
            }
        }
        fclose(mi);
    }
    fflush(logf);
    fsync(fileno(logf));
}

/* Record the last step reached so a hard crash (segfault/OOM-kill) still
 * leaves a breadcrumb even if the dying process cannot run normal logging. */
static void set_step(const char *s) { LAST_STEP = s; }

/* Crash handler: write the last step + memory headroom to the card (and
 * tmpfs) before dying, so a crash is never silent. */
static void crash_handler(int sig) {
    char msg[256];
    int n = snprintf(msg, sizeof msg, "!!! CRASH signal=%d at step=%s\n", sig, LAST_STEP);
    const char *paths[] = { CARD "/disc-install.log", "/tmp/disc-install.log", NULL };
    for (int i = 0; paths[i]; ++i) {
        int fd = open(paths[i], O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd < 0) continue;
        ssize_t w = write(fd, msg, (size_t)n);
        (void)w;
        close(fd);
    }
    /* Also try to record free memory at crash time. */
    FILE *mi = fopen("/proc/meminfo", "r");
    if (mi) {
        char line[128];
        for (int i = 0; i < 3 && fgets(line, sizeof line, mi); ++i)
            if (!strncmp(line, "MemFree:", 8) || !strncmp(line, "MemAvailable:", 13)) {
                int fd = open(CARD "/disc-install.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
                if (fd >= 0) { ssize_t w = write(fd, line, strlen(line)); (void)w; close(fd); }
            }
        fclose(mi);
    }
    /* Re-raise default so the process actually dies (and the player notices). */
    signal(sig, SIG_DFL);
    raise(sig);
}

static void frame(const char *title, const char *one, const char *two,
                  const char *three, const char *action) {
    screen_clear();
    screen_text(180, 51, 3, GREEN, title);
    screen_text(180, 110, 2, WHITE, one);
    screen_text(180, 150, 2, WHITE, two);
    screen_text(180, 192, 2, MUTED, three);
    screen_text(180, 252, 2, AMBER, action);
}

static void action_frame(void) {
    screen_clear();
    screen_text(180, 40, 3, GREEN, "CUSTOM OS");
    screen_text(180, 78, 2, MUTED, "SHA-256");
    draw_marquee(108);
    screen_text(180, 148, 2, WHITE, "REPLACES RECOVERY");
    screen_text(180, 178, 2, WHITE, "THEN MAINOS");
    screen_text(180, 224, 2, AMBER, "PLAY: INSTALL");
    screen_text(180, 256, 2, MUTED, "VOL+: EXIT");
}

static int stop(const char *message) {
    dlog("Stopped: %s", message);
    frame("Stopped", "", "", "Check install log", "Returning to player");
    draw_error_text(128, message);
    if (!screen_show(1)) sleep(6);
    return 1;
}

/* Keys are interpreted by the current screen. */
enum action { ACT_NONE = 0, ACT_PLAY, ACT_VOL_UP, ACT_VOL_DOWN, ACT_EXIT };

/* Wait up to ~30s for a key press. Returns the logical action, or ACT_NONE on
 * timeout. Opens the key device once and reads press events only. */
static enum action wait_action(void) {
    if (screen_show(1)) return ACT_EXIT;
    int keys = disc_hw_keys_open();
    if (keys < 0) return ACT_EXIT;
    enum action result = ACT_NONE;
    for (int i = 0; i < 600; ++i) {
        unsigned code;
        int value;
        usleep(50000);
        if (disc_hw_keys_read(keys, &code, &value) == 1 && value == 1) {
            switch (disc_hw_key_from_code(code)) {
                case DISC_KEY_PLAY:        result = ACT_PLAY;     break;
                case DISC_KEY_VOLUME_UP:   result = ACT_VOL_UP;   break;
                case DISC_KEY_VOLUME_DOWN: result = ACT_VOL_DOWN; break;
                default: break;
            }
            break;
        }
    }
    close(keys);
    return result;
}

/* Both recovery actions are available before MainOS image selection. */
static void decision_frame(void) {
    screen_clear();
    screen_text(180, 51, 3, GREEN, "CUSTOM OS");
    screen_text(180, 123, 2, AMBER, "PLAY: INSTALL OS");
    screen_text(180, 174, 2, AMBER, "VOL-: RECOVERY");
    screen_text(180, 235, 2, MUTED, "VOL+: EXIT");
}

static void recovery_frame(int have_backup) {
    screen_clear();
    screen_text(180, 51, 3, GREEN, "RECOVERY");
    screen_text(180, 104, 2, WHITE, "MAINOS UNCHANGED");
    screen_text(180, 151, 2, AMBER, "PLAY: REINSTALL");
    screen_text(180, 197, 2, have_backup ? AMBER : MUTED,
                have_backup ? "VOL-: RESTORE STOCK" : "NO STOCK BACKUP");
    screen_text(180, 252, 2, MUTED, "VOL+: EXIT");
}

static int restore_and_reboot(void) {
    frame("Restoring", "Checking backup", "and restoring", "stock recovery", "Do not power off");
    if (screen_show(1)) return 1;
    dlog("restore: start -> %s", BACKUP);
    const char *reason = restore_recovery();
    if (reason) { dlog("restore: failed: %s", reason); return stop(reason); }
    dlog("restore: done, rebooting");
    sync();
    frame("Rebooting", "Stock recovery", "verified", "Booting MainOS", "Keep card inserted");
    screen_show(1);
    sleep(2);
    return system("reboot -f") ? stop("Reboot manually") : 0;
}

static void select_frame(int idx) {
    char title[24];
    snprintf(title, sizeof title, "SELECT %d/%d", idx + 1, g_ncand);
    screen_clear();
    screen_text(180, 40, 3, GREEN, title);
    draw_marquee(96);
    screen_text(180, 140, 2, MUTED, g_cand[idx].from_card ? "SD CARD" : "APP FOLDER");
    screen_text(180, 182, 2, AMBER, "PLAY: SELECT");
    screen_text(180, 214, 2, AMBER, "VOL+: NEXT");
    screen_text(180, 246, 2, AMBER, "VOL-: PREV");
    screen_text(180, 278, 2, MUTED, "HOLD POWER: EXIT");
}

/* Poll the nonblocking key fd once. Returns the action or ACT_NONE. */
static enum action poll_key(int keys) {
    unsigned code; int value;
    if (disc_hw_keys_read(keys, &code, &value) == 1 && value == 1) {
        if (code == 264) return ACT_EXIT;
        switch (disc_hw_key_from_code(code)) {
            case DISC_KEY_PLAY:        return ACT_PLAY;
            case DISC_KEY_VOLUME_UP:   return ACT_VOL_UP;
            case DISC_KEY_VOLUME_DOWN: return ACT_VOL_DOWN;
            default: break;
        }
    }
    return ACT_NONE;
}

/* Hold both ends without repainting identical frames or blocking input.
 * Both the text and the window span whole cells, so the last step lands
 * exactly on the final character. Short lines refresh every 30 seconds. */
static enum action wait_marquee(int keys) {
    if (screen_show(1)) return ACT_EXIT;
    int ticks = marquee_ticks();
    for (int i = 0; i < (ticks ? ticks : 600); ++i) {
        usleep(ticks ? MARQUEE_STEP_MS * 1000 : 50000);
        enum action act = poll_key(keys);
        if (act != ACT_NONE) return act;
    }
    advance_marquee();
    return ACT_NONE;
}

static int pick_image(char *out, size_t out_len) {
    int keys = disc_hw_keys_open();
    if (keys < 0) return 1;
    int idx = 0;
    build_marquee(g_cand[idx].name);
    for (;;) {
        select_frame(idx);
        enum action act = wait_marquee(keys);
        if (act == ACT_NONE) continue;
        if (act == ACT_EXIT || act == ACT_PLAY) {
            close(keys);
            if (act == ACT_EXIT) return 1;
            dlog("custom_install: selected candidate %d -> %s", idx, g_cand[idx].path);
            snprintf(out, out_len, "%s", g_cand[idx].path);
            return 0;
        }
        idx = (idx + (act == ACT_VOL_UP ? 1 : g_ncand - 1)) % g_ncand;
        build_marquee(g_cand[idx].name);
    }
}

static int current_version(struct versions *v) {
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

/* The recovery image ships beside the executable inside the app folder. */
static const char *recovery_path(char *out, size_t out_len) {
    struct stat st;
    if (!stat(RECOVERY_IMG, &st) && S_ISREG(st.st_mode)) {
        snprintf(out, out_len, "%s", RECOVERY_IMG);
        return NULL;
    }
    /* Fall back to the card root if the app was launched elsewhere. */
    snprintf(out, out_len, CARD "/%s", RECOVERY_IMG);
    if (!stat(out, &st) && S_ISREG(st.st_mode)) return NULL;
    return "Missing recovery-rootfs.squashfs";
}

static int confirm_install(const char *rootfs, const struct image *payload,
                           const struct image *recovery, int preview) {
    char sha[65];
    sha_text(payload->sha, sha);
    dlog("selected %s sha256=%s", rootfs, sha);
    build_marquee(sha);
    if (preview) {
        action_frame();
        return screen_preview();
    }

    int keys = disc_hw_keys_open();
    if (keys < 0) return 1;
    enum action act;
    do {
        action_frame();
        act = wait_marquee(keys);
    } while (act == ACT_NONE || act == ACT_VOL_DOWN);
    close(keys);
    if (act != ACT_PLAY) return 0;
    frame("Installing", "Checking backup", "Writing and verifying",
          "recovery", "Do not power off");
    if (screen_show(1)) return 1;
    set_step("install-recovery");
    const char *reason = prepare_install(rootfs, payload, recovery);
    if (reason) return stop(reason);
    dlog("Verified recovery and armed MainOS install");
    frame("Rebooting", "Recovery verified", "Next: MainOS", "", "Keep card inserted");
    screen_show(1);
    sync();
    sleep(2);
    return system("reboot -f") ? stop("Reboot manually") : 0;
}

static struct image recovery;

static const char *open_packaged_recovery(int preview) {
    char recpath[128], sha[65];
    const char *reason = recovery_path(recpath, sizeof recpath);
    if (!reason) reason = image_open(&recovery, recpath, RECOV_MAX);
    if (reason) return reason;
    sha_text(recovery.sha, sha);
    if (strcmp(sha, PACKAGED_RECOVERY_SHA)) reason = "Wrong recovery image";
    if (!reason && !preview) reason = image_check_boot(&recovery, 1);
    if (reason) close(recovery.fd);
    return reason;
}

static int recovery_menu(void) {
    struct stat st;
    int have_backup = !lstat(BACKUP, &st) && S_ISREG(st.st_mode);
    recovery_frame(have_backup);
    enum action act = wait_action();
    if (act == ACT_VOL_DOWN && have_backup) return restore_and_reboot();
    if (act != ACT_PLAY) return 0;

    frame("Reinstall?", "Bundled recovery only", "MainOS unchanged",
          "VOL+: Exit", "PLAY: Confirm");
    if (wait_action() != ACT_PLAY) return 0;
    frame("Recovery", "Checking package", "Writing and verifying",
          "recovery only", "Do not power off");
    if (screen_show(1)) return 1;
    set_step("reinstall-recovery");
    const char *reason = open_packaged_recovery(0);
    if (reason) return stop(reason);
    reason = reinstall_recovery(&recovery);
    close(recovery.fd);
    if (reason) return stop(reason);
    dlog("Reinstalled and verified recovery only");
    frame("Verified", "Recovery reinstalled", "MainOS unchanged", "", "Returning to player");
    screen_show(1);
    sleep(3);
    return 0;
}

static int custom_install(const char *rootfs, int preview) {
    static struct image payload;
    const char *reason = open_packaged_recovery(preview);
    if (reason) return stop(reason);
    reason = open_main_image(&payload, rootfs);
    if (reason) {
        close(recovery.fd);
        return stop(reason);
    }
    reason = preview ? image_check_header(&payload) : image_check_boot(&payload, 0);
    int rc = reason ? stop(reason) : confirm_install(rootfs, &payload, &recovery, preview);
    close(payload.fd);
    close(recovery.fd);
    return rc;
}

/* The player chooses among all candidate files. Do not silently leave a
 * different upgrade selected, or overwrite an existing recovery work tree. */
static const char *card_status(const struct stat *source) {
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

static void prompt(const struct versions *now, const struct versions *target) {
    char os[32], recovery[32];
    snprintf(os, sizeof os, "OS %d to %d", now->main_os, target->main_os);
    snprintf(recovery, sizeof recovery, "Recovery %d to %d", now->recovery, target->recovery);
    frame("Signed OTA", os, recovery, "Move ZIP to card root", "Play: stage   Vol: no");
}

int main(int argc, char **argv) {
    struct versions now, target;
    /* Leave a trace on any hard crash (segfault/bus/OOM-kill) so a silent
     * crash still records the last step and memory headroom to the card. */
    signal(SIGSEGV, crash_handler);
    signal(SIGBUS,  crash_handler);
    signal(SIGILL,  crash_handler);
    signal(SIGABRT, crash_handler);
    dlog("=== app start argc=%d ===", argc);
    set_step("app-start");
    if (argc == 3 && !strcmp(argv[1], "--check")) {
        if (!is_zip(argv[2])) {
            struct image img;
            char sha[65];
            const char *why = open_main_image(&img, argv[2]);
            if (!why) {
                why = image_check_boot(&img, 0);
                close(img.fd);
            }
            if (why) { fprintf(stderr, "%s\n", why); return 1; }
            sha_text(img.sha, sha);
            printf("SquashFS boot files OK, SHA256 %s\n", sha);
            return 0;
        }
        const char *reason = verify_ota(argv[2], &target);
        if (reason) { fprintf(stderr, "%s\n", reason); return 1; }
        printf("Verified OS %d and recovery %d\n", target.main_os, target.recovery);
        return 0;
    }
    int preview = argc == 2 && !strcmp(argv[1], "--preview");
    if (argc != 1 && !preview) return 1;
    if (!current_version(&now)) return stop("Not DISC main OS");

    if (!preview) {
        decision_frame();
        enum action act;
        do act = wait_action(); while (act == ACT_NONE);
        if (act == ACT_VOL_DOWN) return recovery_menu();
        if (act != ACT_PLAY) return 0;
    }

    /* Resolve the input image. First scan the app folder (cwd) and the SD-card
     * root for installable *.squashfs MainOS images. If several are found, let
     * the user pick one with +vol/-vol and install it with play. A single
     * candidate is installed directly. With no squashfs, fall back to an OTA
     * update.zip in either location. */
    char inpath[280];
    const char *src = NULL;
    int is_rootfs = 0;
    struct stat source;
    int ncand = scan_candidates();
    dlog("main: found %d squashfs candidate(s)", ncand);
    if (ncand > 0) {
        if (ncand == 1 || preview) {
            /* One image, or a documentation preview: no interactive selection,
             * use the first candidate directly. */
            snprintf(inpath, sizeof inpath, "%s", g_cand[0].path);
            src = inpath;
        } else {
            /* Several images: let the user choose which to install. */
            if (pick_image(inpath, sizeof inpath)) return 1;
            src = inpath;
        }
        is_rootfs = 1;
    } else if (!lstat(INPUT, &source) && S_ISREG(source.st_mode)) {
        src = INPUT;
    } else if (!lstat(CARD "/" INPUT, &source) && S_ISREG(source.st_mode)) {
        snprintf(inpath, sizeof inpath, "%s/%s", CARD, INPUT);
        src = inpath;
    } else {
        return stop("No rootfs or update.zip");
    }
    if (is_rootfs) {
        frame("SD rootfs", "Checking image", "Calculating SHA256", "Keep card inserted", "");
        if (!preview && screen_show(1)) return 1;
        return custom_install(src, preview);
    }
    if (now.recovery < 0) return stop("Unknown recovery version");
    frame("Firmware", "Checking signatures", "and image hashes", "Keep card inserted", "Nothing is written");
    if (!preview && screen_show(1)) return 1;
    const char *reason = verify_ota(src, &target);
    if (reason) return stop(reason);
    if (target.main_os < now.main_os || target.recovery < now.recovery) return stop("Downgrade blocked");
    prompt(&now, &target);
    if (preview) return screen_preview();
    reason = card_status(&source);
    if (reason) return stop(reason);
    if (wait_action() != ACT_PLAY) return 0;
    struct stat last;
    if (lstat(src, &last) || source.st_dev != last.st_dev || source.st_ino != last.st_ino ||
        source.st_size != last.st_size || source.st_mtime != last.st_mtime || source.st_ctime != last.st_ctime)
        return stop("Package changed");
    reason = card_status(&source);
    if (reason) return stop(reason);
    char dest[96];
    snprintf(dest, sizeof dest, CARD "/" PRODUCT "_update_v%d.zip", target.main_os);
    if (rename(src, dest)) return stop("Cannot move ZIP");
    sync();
    frame("ZIP staged", "Open System Settings", "System Update", "Local Update", "Play: return");
    wait_action();
    return 0;
}
