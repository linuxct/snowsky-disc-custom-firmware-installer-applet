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
#include "../snowsky-disc-sdk/include/display.h"
#include "verify.h"
#include "session.h"

#define CARD "/tmp/sdcard"
#define INPUT "update.zip"
#define ROOTFS "rootfs.squashfs"
#define RECOVERY_IMG "recovery-rootfs.squashfs"
/* The app folder on the card (this zip extracts to this name). Used to build
 * a card-relative path for files selected inside the app folder, which the
 * recovery resolves against its own /tmp/sdcard mount. */
#define APP_FOLDER "disc-custom-firmware-installer"
#define PRODUCT "SNOWSKY_DISC"
#define VERSION_FILE "/etc/product_version/version.in"
/* Partition capacities from the device NAND table: MainOS rootfs 128 MiB,
 * recovery rootfs 25 MiB. Keep a small margin so a borderline image is
 * rejected before we erase anything. */
#define MAIN_MAX (120LL * 1024 * 1024)
#define RECOV_MAX (24LL * 1024 * 1024)
#define FLAG_RECOVERY "ota:kernel2"
#define FLAG_MAIN "ota:kernel"

/* Candidates offered for installation: plain *.squashfs MainOS images found
 * in the app folder (cwd) or at the SD-card root. The recovery image is not a
 * MainOS payload, so it is never offered. */
#define MAX_CANDIDATES 16
#define NAME_MAX_LEN 96
/* Marquee geometry: the filename is drawn at scale 2 (12 screen px per
 * character cell). The visible window is the circle's chord at the filename's
 * y (~312px = 156 two-px columns). Long names scroll through this window;
 * short names are shown static (no scroll). */
#define MARQUEE_SCALE 2
#define MARQUEE_CELL 12            /* 6 chars * 2 scale px per cell */
/* The filename band sits at y=96..109, where the 360px circle's chord is
 * ~318px. A 150-word window = 300px fits inside that chord with ~9px margin
 * each side, so glyphs are never cut by the round border. 156 words (312px)
 * was too wide and clipped at the edges. */
#define MARQUEE_WIN_WORDS 150      /* 300px window, inside the ~318px chord */
#define MARQUEE_BUF_WORDS (MAX_CANDIDATES > 0 ? (NAME_MAX_LEN * 6 + 24) : 0)
/* Pre-rendered marquee source for the highlighted candidate, rebuilt when the
 * selection changes. */
static unsigned g_marquee[MARQUEE_BUF_WORDS];
static int g_marquee_words;        /* words used by the current name */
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
    if (!strcasecmp(base, RECOVERY_IMG)) return; /* recovery, not a payload */
    int n = g_ncand;
    /* dir is "." or CARD ("/tmp/sdcard"); base is < NAME_MAX_LEN. Both fit. */
    snprintf(g_cand[n].path, sizeof g_cand[n].path, "%s/%s", dir, base);
    memcpy(g_cand[n].name, base, baselen);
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

enum { WHITE = 0xf3f7fa, MUTED = 0x98b2ca, GREEN = 0x6eebbd, AMBER = 0xffc674 };

/* Diagnostic log written to the card so a crash leaves a trace of the last
 * step reached. Every line is flushed immediately. Also records free memory
 * at each step so we can see if an OOM is the cause. Logs go to the SD card
 * first; if the card is not mounted/writable yet, we fall back to tmpfs so a
 * crash ALWAYS leaves a trace (the user can pull it after a reboot). */
static const char *LAST_STEP = "start";
static void dlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void dlog(const char *fmt, ...) {
    static FILE *logf = NULL;
    if (!logf) {
        logf = fopen(CARD "/disc-install.log", "a");
        if (!logf) logf = fopen("/tmp/disc-install.log", "a"); /* tmpfs fallback */
        if (!logf) return;
        setvbuf(logf, NULL, _IONBF, 0);
    }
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

/* Backup-choice screen shown when a recovery backup already exists on the
 * card. Play replaces the backup, -vol skips and flashes directly, +vol exits. */
static void backup_frame(void) {
    screen_clear();
    /* Title at y=60 (scale 3, 21px tall -> 60..81) clears the circle edge with
     * ~13px margin; body and actions shifted down to match, all inside. */
    screen_text(180, 60, 3, GREEN, "BACKUP EXISTS");
    screen_text(180, 108, 2, MUTED, "RECOVERY ON CARD");
    screen_text(180, 148, 2, WHITE, "REPLACE IT?");
    screen_text(180, 206, 2, AMBER, "PLAY: REPLACE");
    screen_text(180, 238, 2, AMBER, "VOL-: SKIP");
    screen_text(180, 270, 2, MUTED, "VOL+: EXIT");
}

/* Action screen: title, CRC fingerprint, two info lines, then the two button
 * actions (play installs, +vol exits). The restore option lives on the
 * first-run decision screen, not here. */
static void action_frame(const char *crc) {
    screen_clear();
    screen_text(180, 40, 3, GREEN, "CUSTOM OS");
    screen_text(180, 84, 2, MUTED, crc);          /* "CRC:xxxxxxxx" */
    screen_text(180, 124, 2, WHITE, "WRITES RECOVERY");
    screen_text(180, 160, 2, WHITE, "THEN MAINOS");
    screen_text(180, 224, 2, AMBER, "PLAY: INSTALL");
    screen_text(180, 256, 2, MUTED, "VOL+: EXIT");
}

static int stop(const char *message) {
    frame("Not staged", message, "", "No changes made", "Returning to player");
    if (!screen_show(1)) sleep(6);
    return 1;
}

/* User actions. Play installs; +vol exits; -vol is ignored on the install
 * screen (restore lives on the first-run decision screen). */
enum action { ACT_NONE = 0, ACT_PLAY, ACT_VOL_UP, ACT_VOL_DOWN };

/* Wait up to ~30s for a key press. Returns the logical action, or ACT_NONE on
 * timeout. Opens the key device once and reads press events only. */
static enum action wait_action(void) {
    if (screen_show(1)) return ACT_NONE;
    int keys = disc_hw_keys_open();
    if (keys < 0) return ACT_NONE;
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

/* First screen of the app: ask what to do BEFORE any image selection, so the
 * user always has an exit and a restore option up front. PLAY proceeds to the
 * image selection, VOL- restores the stock recovery from the backup (only
 * offered when one exists), VOL+ exits. */
static void decision_frame(int has_restore) {
    screen_clear();
    screen_text(180, 40, 3, GREEN, "CUSTOM OS");
    screen_text(180, 110, 2, WHITE, "INSTALL CUSTOM OS");
    if (has_restore) {
        screen_text(180, 150, 2, WHITE, "OR RESTORE RECOVERY");
        screen_text(180, 208, 2, AMBER, "PLAY: INSTALL");
        screen_text(180, 240, 2, AMBER, "VOL-: RESTORE");
        screen_text(180, 272, 2, MUTED, "VOL+: EXIT");
    } else {
        screen_text(180, 224, 2, AMBER, "PLAY: INSTALL");
        screen_text(180, 256, 2, MUTED, "VOL+: EXIT");
    }
}

/* Write the stock recovery back from the card backup, then reboot to
 * MainOS. Shared by the first-run decision screen and the install screen. */
static int restore_and_reboot(const char *backup) {
    frame("Restoring", "Writing stock", "recovery from", "backup", "Do not power off");
    screen_show(1);
    dlog("restore: start -> %s", backup);
    const char *reason = restore_recovery(backup);
    if (reason) { dlog("restore: failed: %s", reason); return stop(reason); }
    dlog("restore: done, rebooting");
    sync();
    frame("Rebooting", "Booting stock", "recovery restored", "from SD card", "Keep card inserted");
    screen_show(1);
    sleep(2);
    system("reboot -f");
    return 0;
}

/* Show the first-run decision screen and wait for the choice. Returns 0 when
 * the user chose (check *restore), 1 to exit, -1 if the screen died. */
static int ask_first(int *restore) {
    char backup[128];
    snprintf(backup, sizeof backup, CARD "/recovery-backup.mtd");
    int have_backup = !access(backup, F_OK);
    *restore = 0;
    decision_frame(have_backup);
    if (screen_show(1)) return -1;
    dlog("app: first-run decision shown (have_backup=%d)", have_backup);
    for (;;) {
        enum action act = wait_action();
        if (act == ACT_PLAY) { dlog("app: user chose install"); return 0; }
        if (act == ACT_VOL_UP) { dlog("app: user exited (+vol)"); return 1; }
        if (act == ACT_VOL_DOWN && have_backup) {
            *restore = 1;
            dlog("app: user chose restore (-vol)");
            return 0;
        }
        /* ACT_NONE (timeout): re-show so it never blanks, keep waiting. */
        if (act == ACT_NONE) {
            decision_frame(have_backup);
            if (screen_show(1)) return -1;
        }
    }
}

/* Rebuild the marquee source buffer for the highlighted candidate. Returns the
 * number of words the name occupies (0 if it fits without scrolling). */
static int build_marquee(int idx) {
    g_marquee_words = screen_text_buf(g_marquee, (int)sizeof g_marquee / sizeof g_marquee[0],
                                      g_cand[idx].name);
    return g_marquee_words;
}

/* Selection screen for choosing which squashfs to install. Shows the
 * highlighted file's name, its index, and the three button actions. Long names
 * are drawn as a marquee: start is the buffer word offset that scrolls through
 * the centered window; 0 means "show from the beginning" (used for names that
 * fit without scrolling). idx is 0-based; total is the candidate count. */
static void select_frame(int idx, int total, int start) {
    char title[24];
    snprintf(title, sizeof title, "SELECT %d/%d", idx + 1, total);
    screen_clear();
    screen_text(180, 40, 3, GREEN, title);
    if (g_marquee_words > MARQUEE_WIN_WORDS) {
        /* Long name: scroll a chord-wide window over the pre-rendered buffer,
         * clipped to the circle so nothing spills past the round edge. */
        screen_blit(g_marquee, g_marquee_words, start, MARQUEE_WIN_WORDS, 96, WHITE);
    } else {
        /* Fits: draw the whole name centered, no scroll. */
        char shown[NAME_MAX_LEN + 1];
        snprintf(shown, sizeof shown, "%s", g_cand[idx].name);
        screen_text(180, 96, 2, WHITE, shown);
    }
    screen_text(180, 140, 2, MUTED, g_cand[idx].from_card ? "SD CARD" : "APP FOLDER");
    screen_text(180, 200, 2, AMBER, "PLAY: INSTALL");
    screen_text(180, 232, 2, AMBER, "VOL+: NEXT");
    screen_text(180, 264, 2, AMBER, "VOL-: PREV");
}

/* Maximum scroll offset for the marquee: the name must stay fully visible by
 * scrolling, so the window can advance until its last word reaches the name's
 * end. 0 when the name fits without scrolling. */
static int marquee_max_start(void) {
    if (g_marquee_words <= MARQUEE_WIN_WORDS) return 0;
    return g_marquee_words - MARQUEE_WIN_WORDS;
}

/* Readable marquee pacing. One scroll step is one character cell (6 buffer
 * words = 12 screen px). The marquee ping-pongs: it scrolls to the end, holds
 * so the tail is readable, scrolls back, holds at the start. A key press is
 * checked every step and breaks out immediately. */
#define MARQUEE_STEP_WORDS 6       /* one character cell per step */
#define MARQUEE_STEP_MS 110        /* ~9 steps/s: readable, not a smear */
#define MARQUEE_HOLD_STEPS 8       /* pause ~0.9s at each end */

/* Poll the nonblocking key fd once. Returns the action or ACT_NONE. */
static enum action poll_key(int keys) {
    if (keys < 0) return ACT_NONE;
    unsigned code; int value;
    if (disc_hw_keys_read(keys, &code, &value) == 1 && value == 1) {
        switch (disc_hw_key_from_code(code)) {
            case DISC_KEY_PLAY:        return ACT_PLAY;
            case DISC_KEY_VOLUME_UP:   return ACT_VOL_UP;
            case DISC_KEY_VOLUME_DOWN: return ACT_VOL_DOWN;
            default: break;
        }
    }
    return ACT_NONE;
}

/* Cycle through the detected squashfs candidates with +vol (next) and -vol
 * (prev); play confirms the highlighted one and returns its full path in
 * out. Long names scroll as a readable ping-pong marquee while the user
 * waits. Returns 0 on selection, 1 if the screen died. */
static int pick_image(char *out, size_t out_len) {
    int idx = 0;
    int start = 0;                 /* current marquee scroll offset (words) */
    build_marquee(idx);
    int maxstart = marquee_max_start();
    for (;;) {
        select_frame(idx, g_ncand, start);
        if (screen_show(1)) return 1;
        int keys = disc_hw_keys_open();
        enum action act = ACT_NONE;
        if (maxstart > 0) {
            /* Animate the marquee: ping-pong, one cell per step, holding at
             * each end. Re-show every step; a key press ends the animation. */
            int dir = 1, hold = 0;
            while (act == ACT_NONE) {
                if (hold > 0) {
                    hold--;
                } else {
                    start += dir * MARQUEE_STEP_WORDS;
                    if (start >= maxstart) { start = maxstart; dir = -1; hold = MARQUEE_HOLD_STEPS; }
                    else if (start <= 0)    { start = 0;        dir = 1;  hold = MARQUEE_HOLD_STEPS; }
                }
                select_frame(idx, g_ncand, start);
                if (screen_show(1)) { close(keys); return 1; }
                act = poll_key(keys);
                if (act == ACT_NONE) usleep(MARQUEE_STEP_MS * 1000);
            }
        } else {
            /* Name fits: static screen, just wait for a key up to ~30s. */
            for (int tick = 0; tick < 600 && act == ACT_NONE; ++tick) {
                act = poll_key(keys);
                if (act == ACT_NONE) usleep(50000);
            }
        }
        if (keys >= 0) close(keys);
        if (act == ACT_PLAY) {
            dlog("custom_install: selected candidate %d -> %s", idx, g_cand[idx].path);
            snprintf(out, out_len, "%s", g_cand[idx].path);
            return 0;
        }
        if (act == ACT_VOL_UP)   { idx = (idx + 1) % g_ncand; start = 0; build_marquee(idx); maxstart = marquee_max_start(); }
        else if (act == ACT_VOL_DOWN) { idx = (idx - 1 + g_ncand) % g_ncand; start = 0; build_marquee(idx); maxstart = marquee_max_start(); }
        /* timeout with no key: loop re-shows and keeps animating */
    }
}

static int current_version(struct versions *v) {
    FILE *f = fopen(VERSION_FILE, "r");
    if (!f) return 0;
    char os[16];
    int fields = fscanf(f, "PRODUCT=" PRODUCT "\nMAIN_OS_VER=%6d\nRECOVERY_OS_VER=%6d\nOS_TYPE=%15s",
                        &v->main_os, &v->recovery, os);
    fclose(f);
    return fields == 3 && !strcmp(os, "MAIN_OS");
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

/* Build a CARD-RELATIVE path for the selected image and write it to the card
 * so the recovery flashes exactly this file. The absolute path differs between
 * MainOS and recovery: the SD card may be mounted at a different location (or
 * a symlink) in each OS, and the app's cwd is the app folder, not a fixed
 * path. A card-RELATIVE path is the only one valid in both, because recovery
 * mounts the card at /tmp/sdcard and resolves the selection as
 * /tmp/sdcard/<relpath>.
 *
 * To be robust against the card being mounted elsewhere or via a symlink in
 * MainOS, we resolve BOTH the selected file and the card root with realpath()
 * and compute the relative path between the two canonical paths. This works
 * whether the file is at the card root or inside the app folder, and does not
 * assume the MainOS mount point equals the recovery one.
 *
 * Returns 0 on success, non-zero if the path could not be made card-relative. */
static int write_selection(const char *rootfs) {
    char realfile[280], realcard[280], relbuf[280];
    /* Canonical absolute path of the selected image in THIS (MainOS) view. */
    if (!realpath(rootfs, realfile)) {
        dlog("selection: realpath(%s) failed: %s", rootfs, strerror(errno));
        return 1;
    }
    /* Canonical absolute path of the card root in THIS view. If /tmp/sdcard is
     * not resolvable, fall back to the literal CARD so we still try. */
    if (!realpath(CARD, realcard)) snprintf(realcard, sizeof realcard, "%s", CARD);
    dlog("selection: realfile='%s' realcard='%s'", realfile, realcard);

    const char *rel;
    size_t clen = strlen(realcard);
    if (!strncmp(realfile, realcard, clen) && realfile[clen] == '/') {
        /* The file is under the card root: strip the card prefix. */
        rel = realfile + clen + 1;
    } else {
        /* The file is NOT under the canonical card root (e.g. the app folder is
         * a different mount). Map it to the app folder on the card by name. */
        const char *base = strrchr(realfile, '/');
        base = base ? base + 1 : realfile;
        snprintf(relbuf, sizeof relbuf, "%s/%s", APP_FOLDER, base);
        rel = relbuf;
    }
    while (*rel == '/') rel++;
    if (!*rel || !strcmp(rel, "..") || !strncmp(rel, "../", 3)) {
        dlog("selection: refusing unsafe relpath '%s'", rel);
        return 1;
    }
    /* Write the selection file to the CARD ROOT (the canonical realcard we
     * resolved above), NOT to a hardcoded /tmp/sdcard path. The card is the
     * only filesystem shared between MainOS and recovery, so writing to the
     * real card root guarantees the recovery (which mounts the card at
     * /tmp/sdcard) finds it, even if MainOS mounts the card elsewhere. */
    char selfile[300];
    snprintf(selfile, sizeof selfile, "%s/%s", realcard, "install-file-selection.txt");
    FILE *f = fopen(selfile, "w");
    if (!f) { dlog("selection: cannot open %s: %s", selfile, strerror(errno)); return 1; }
    fprintf(f, "%s\n", rel);
    fclose(f);
    sync();
    dlog("selection: wrote card-relative path '%s' to %s", rel, selfile);
    return 0;
}

/* Validate both images before any write, then show the warning and install:
 * flash the custom recovery to the recovery partition, flip the boot flag to
 * recovery, and reboot. The custom recovery then flashes the selected image to
 * MainOS offline. */
static int custom_install(const char *rootfs, int preview) {
    char recpath[128], rdigest[21], mdigest[21];
    set_step("custom-install-enter");
    dlog("custom_install: enter rootfs=%s preview=%d", rootfs, preview);
    const char *reason = recovery_path(recpath, sizeof recpath);
    if (reason) { dlog("custom_install: recovery_path failed: %s", reason); return stop(reason); }
    dlog("custom_install: recovery_path ok -> %s", recpath);
    set_step("crc-recovery");
    reason = inspect_image(recpath, RECOV_MAX, rdigest);
    if (reason) { dlog("custom_install: rec inspect failed: %s", reason); return stop(reason); }
    dlog("custom_install: rec inspect ok %s", rdigest);
    set_step("crc-main");
    reason = inspect_image(rootfs, MAIN_MAX, mdigest);
    if (reason) { dlog("custom_install: main inspect failed: %s", reason); return stop(reason); }
    dlog("custom_install: main inspect ok %s", mdigest);
    /* Offer the restore action only when a stock recovery backup exists. */
    char backup[128];
    snprintf(backup, sizeof backup, CARD "/recovery-backup.mtd");
    int have_backup = !access(backup, F_OK);

    /* Label the fingerprint so it is clearly a CRC, not a version or hash. */
    char crc[32];
    snprintf(crc, sizeof crc, "CRC:%s", mdigest);
    action_frame(crc);
    if (preview) return screen_preview();

    enum action act;
    for (;;) {
        act = wait_action();
        if (act == ACT_PLAY) break;
        if (act == ACT_VOL_UP) { dlog("custom_install: user exited (+vol)"); return 0; }
        /* ACT_NONE (timeout) or -vol: keep waiting, but re-show the screen
         * so it never blanks out. */
        if (act == ACT_NONE || act == ACT_VOL_DOWN) {
            action_frame(crc);
            if (screen_show(1)) return 0;
        }
    }

    /* Play: install. Switch to the Installing screen IMMEDIATELY. The images
     * were just validated above; a second full read only adds memory pressure
     * on this tight device, so flash straight away. */
    /* If a backup already exists on the card, ask the user whether to replace
     * it or skip the backup and flash directly. No backup -> just back up. */
    int do_backup = 1;
    if (have_backup && !preview) {
        backup_frame();
        screen_show(1);
        dlog("custom_install: backup exists, asking user");
        for (;;) {
            enum action act = wait_action();
            if (act == ACT_PLAY)      { do_backup = 1; dlog("custom_install: user chose REPLACE backup"); break; }
            if (act == ACT_VOL_DOWN)  { do_backup = 0; dlog("custom_install: user chose SKIP backup"); break; }
            if (act == ACT_VOL_UP)    { dlog("custom_install: user exited at backup prompt"); return 0; }
            /* ACT_NONE (timeout): re-show so it never blanks, keep waiting. */
            backup_frame();
            if (screen_show(1)) return 0;
        }
    }

    if (do_backup)
        frame("Installing", "Backing up", "recovery, then", "flashing MainOS", "Do not power off");
    else
        frame("Installing", "Skipping", "backup, flashing", "MainOS", "Do not power off");
    screen_show(1);
    dlog("custom_install: confirmed, proceeding to %s", do_backup ? "backup+flash" : "flash (backup skipped)");
    if (!screen_show(1)) {
        if (do_backup) {
            /* Save the stock recovery partition to the card first, so it can be
             * restored later. */
            dlog("custom_install: backup_partition start -> %s", backup);
            reason = backup_partition("rootfs2", backup);
            if (reason) { dlog("custom_install: backup failed: %s", reason); return stop(reason); }
            dlog("custom_install: backup done");
        } else {
            dlog("custom_install: backup skipped by user, flashing directly");
        }
        /* Install the custom recovery, then point the next boot at recovery.
         * The recovery itself writes MainOS offline after the reboot. */
        dlog("custom_install: flash_and_boot start");
        reason = flash_and_boot(recpath, "rootfs2", FLAG_RECOVERY);
        if (reason) { dlog("custom_install: flash failed: %s", reason); return stop(reason); }
        /* Record WHICH image the user selected, as a card-relative path, so the
         * recovery flashes this exact file and not a hardcoded rootfs.squashfs.
         * The absolute path differs between MainOS and recovery; the card is
         * the only shared filesystem, so the path must be card-relative. */
        if (write_selection(rootfs))
            dlog("custom_install: WARNING could not write selection file");
        dlog("custom_install: flash done, rebooting");
        sync();
        frame("Rebooting", "Booting custom recovery", "It will flash MainOS", "from the SD card", "Keep card inserted");
        screen_show(1);
        sleep(2);
        system("reboot -f");
    }
    return 0;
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
            char digest[21];
            const char *why = inspect_image(argv[2], MAIN_MAX, digest);
            if (why) { fprintf(stderr, "%s\n", why); return 1; }
            printf("SquashFS header OK, CRC32 %s\n", digest);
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

    /* First ask what the user wants to do: install a custom OS, restore the
     * stock recovery from the backup, or exit. This runs before any image is
     * scanned or selected, so there is always an exit and a restore option. */
    if (!preview) {
        int restore = 0;
        int r = ask_first(&restore);
        if (r == 1) return 0;              /* user exited (+vol) */
        if (r == -1) return 1;             /* screen died */
        if (restore) {
            char backup[128];
            snprintf(backup, sizeof backup, CARD "/recovery-backup.mtd");
            return restore_and_reboot(backup);
        }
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
        frame("SD rootfs", "Reading image", "Calculating CRC32", "Keep card inserted", "");
        if (!preview && screen_show(1)) return 1;
        return custom_install(src, preview);
    }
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
    frame("ZIP staged", "Settings - System Settings", "System Update", "Local Update", "Play: return");
    wait_action();
    return 0;
}
