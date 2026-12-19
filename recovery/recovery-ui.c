/*
 * Custom SNOWSKY DISC recovery installer UI.
 *
 * Replaces FiiO's stock recovery entirely. Draws its own framebuffer UI (the
 * same 360x360 style as the MainOS app) and drives the offline MainOS flash
 * with standard mtd-utils only. No FiiO binary is invoked: the stock
 * /usr/bin/recovery is never started, so the FiiO Chinese/English recovery
 * screen never appears.
 *
 * Flow:
 *   1. mount the SD card, locate rootfs.squashfs
 *   2. validate the SquashFS 4.0 header and size
 *   3. feed the hardware watchdog while flashing
 *   4. erase + write the MainOS rootfs partition, blink "FLASHING"
 *   5. verify the readback (head + tail) against the source
 *   6. flip the boot flag back to MainOS and reboot
 *
 * Build: see Makefile target recovery-ui. Linked dynamically against the
 * recovery rootfs' own libc (glibc 2.29), so the binary is a few KB.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <pthread.h>
#include <unistd.h>
#include "../../snowsky-disc-sdk/include/display.h"

#define CARD      "/tmp/sdcard"
/* Default image if no selection file is present (backwards compatibility with
 * older applets that did not write one). */
#define IMG       CARD "/rootfs.squashfs"
/* The MainOS app writes the user's selected image here as a CARD-RELATIVE path
 * before rebooting into recovery. We resolve it against our own /tmp/sdcard
 * mount, because the absolute path differs between MainOS and recovery. */
#define SELECTION CARD "/install-file-selection.txt"
/* Logs live on the SD card so they survive the flash and reboot (tmpfs does
 * not). Written throughout the whole process; flushed after every line. */
#define LOG       CARD "/disc-recovery.log"
#define FAILFLAG  CARD "/disc-install.failed"
#define MAX_IMAGE (120LL * 1024 * 1024)   /* MainOS rootfs partition margin */
#define VERIFY    (4 * 1024 * 1024)      /* readback verify window, bytes */

enum { WHITE = 0xf3f7fa, MUTED = 0x98b2ca, GREEN = 0x6eebbd, AMBER = 0xffc674,
       RED = 0xff6b6b, DARK_BLINK = 0x101927 };

/* The image to flash, resolved at runtime. Defaults to the legacy
 * rootfs.squashfs; overridden by the MainOS app's selection file so the
 * recovery flashes exactly the file the user picked. */
static char img_path[280] = IMG;

static FILE *logf;
static void logline(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (logf) {
        vfprintf(logf, fmt, ap);
        fputc('\n', logf);
        fflush(logf);
        /* Flush to the SD card so the line survives a crash or power loss. */
        int fd = fileno(logf);
        if (fd >= 0) fsync(fd);
    }
    va_end(ap);
    /* Mirror to stderr so a crash still leaves a trace on the console. */
    fprintf(stderr, "[rec] ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    fflush(stderr);
}

/* Dump the real /proc/mtd to the card log so the actual on-device format and
 * partition names are visible (no more guessing). */
static void dump_proc_mtd(void) {
    FILE *f = fopen("/proc/mtd", "r");
    if (!f) { logline("/proc/mtd: cannot open"); return; }
    char line[256];
    logline("--- /proc/mtd begin ---");
    while (fgets(line, sizeof line, f)) {
        size_t n = strlen(line);
        while (n && (line[n-1] == '\n' || line[n-1] == '\r')) line[--n] = '\0';
        logline("mtd| %s", line);
    }
    logline("--- /proc/mtd end ---");
    fclose(f);
}

/* Resolve an mtd partition label (e.g. "rootfs") to /dev/mtdN using FiiO's own
 * proven helper (ota_utils.sh mtd_name_to_dev), the same one the MainOS app
 * uses successfully. This avoids reimplementing the /proc/mtd parse in C,
 * which kept failing on the real device format. */
static int mtd_dev(const char *name, char *out, size_t out_len) {
    char cmd[160];
    snprintf(cmd, sizeof cmd,
             ". /etc/ota_bin/ota_utils.sh >/dev/null 2>&1; mtd_name_to_dev %s 2>/dev/null",
             name);
    FILE *p = popen(cmd, "r");
    if (!p) return -1;
    char dev[64] = {0};
    if (!fgets(dev, sizeof dev, p)) { pclose(p); return -1; }
    int rc = pclose(p);
    size_t n = strlen(dev);
    while (n && (dev[n-1] == '\n' || dev[n-1] == '\r' || dev[n-1] == ' ')) dev[--n] = '\0';
    /* Accept ONLY a valid /dev/mtdN path; reject anything else (empty, an
     * error string, or a bare partition-not-found message). The previous
     * check was inverted and discarded every good result. */
    if (rc != 0 || strncmp(dev, "/dev/mtd", 8) != 0) {
        logline("mtd_name_to_dev %s -> '%s' (rc=%d) REJECTED", name, dev, rc);
        return -1;
    }
    snprintf(out, out_len, "%s", dev);
    logline("resolved %s -> %s", name, dev);
    return 0;
}

/* Run a command, returning its exit status (or -1 on fork/exec failure). */
static int run(const char *cmd) {
    int rc = system(cmd);
    if (rc == -1) return -1;
    return WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
}

static void fail(const char *msg) {
    logline("FAILED: %s", msg);
    screen_clear();
    screen_text(180, 120, 3, RED, "INSTALL");
    screen_text(180, 170, 2, RED, "FAILED");
    screen_text(180, 210, 2, MUTED, msg);
    screen_show(1);
    sleep(5);
    /* Mark failure so a later boot knows, then halt for inspection. */
    FILE *f = fopen(FAILFLAG, "w");
    if (f) { fprintf(f, "%s\n", msg); fclose(f); }
    /* Do not reboot into a possibly half-written system; stay in recovery. */
    for (;;) pause();
}

/* Feed the hardware watchdog from a background child while we flash. */
static pid_t feed_watchdog(void) {
    pid_t pid = fork();
    if (pid == 0) {
        /* Child: keep feeding until the parent dies. */
        while (1) {
            if (run("/usr/bin/cmd_watchdog feed >/dev/null 2>&1") != 0) break;
            usleep(4 * 1000 * 1000);
        }
        _exit(0);
    }
    if (pid > 0) run("/usr/bin/cmd_watchdog start 60000 >/dev/null 2>&1");
    return pid;
}

static void stop_watchdog(pid_t pid) {
    if (pid > 0) { kill(pid, 9); waitpid(pid, NULL, 0); }
    run("/usr/bin/cmd_watchdog stop >/dev/null 2>&1");
}

/* Locate and mount the SD card. Tries the known block nodes first, then any
 * /dev/sd* partition, mirroring the stock discovery order. The card is
 * considered mounted once the MainOS selection file OR the legacy default
 * image is present, so a user-selected image is found even when
 * rootfs.squashfs does not exist. */
static int card_ready(void) {
    return access(SELECTION, F_OK) == 0 || access(IMG, F_OK) == 0;
}
static int mount_sdcard(void) {
    mkdir(CARD, 0755);
    const char *try[] = { "/dev/mmcblk0p1", "/dev/sda1", NULL };
    for (int i = 0; try[i]; ++i) {
        if (access(try[i], F_OK)) continue;
        char cmd[160];
        snprintf(cmd, sizeof cmd, "mount -o iocharset=utf8 %s %s 2>/dev/null || mount %s %s 2>/dev/null",
                 try[i], CARD, try[i], CARD);
        if (run(cmd) == 0 && card_ready()) return 0;
    }
    DIR *d = opendir("/dev");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (strncmp(e->d_name, "sd", 2) || !isdigit((unsigned char)e->d_name[2])) continue;
            char path[280], cmd[320];
            snprintf(path, sizeof path, "/dev/%s", e->d_name);
            snprintf(cmd, sizeof cmd, "mount -o iocharset=utf8 %s %s 2>/dev/null || mount %s %s 2>/dev/null",
                     path, CARD, path, CARD);
            if (run(cmd) == 0 && card_ready()) { closedir(d); return 0; }
        }
        closedir(d);
    }
    return -1;
}

/* Read the MainOS app's selection file (a CARD-RELATIVE path written before
 * rebooting) and resolve it against our own /tmp/sdcard mount into img_path.
 * If no selection file exists, img_path keeps the legacy rootfs.squashfs
 * default so older applets still work. Returns 0 if a selection was applied. */
static int apply_selection(void) {
    FILE *f = fopen(SELECTION, "r");
    if (!f) { logline("no selection file; using default %s", IMG); return 0; }
    char rel[256] = {0};
    if (!fgets(rel, sizeof rel, f)) { fclose(f); logline("selection file unreadable"); return 0; }
    fclose(f);
    size_t n = strlen(rel);
    while (n && (rel[n-1] == '\n' || rel[n-1] == '\r' || rel[n-1] == ' ')) rel[--n] = '\0';
    if (!*rel) { logline("selection file empty"); return 0; }
    /* Reject anything that could escape the card root. */
    if (!strncmp(rel, "/", 1) || strstr(rel, "..")) {
        logline("selection '%s' rejected (must be card-relative)", rel);
        return 0;
    }
    snprintf(img_path, sizeof img_path, "%s/%s", CARD, rel);
    logline("selection applied: flashing '%s' (rel '%s')", img_path, rel);
    return 1;
}

/* Validate the SquashFS 4.0 header and size before any erase. Flashes the
 * image at img_path (the user's selection, or the legacy default). */
static long long validate_image(void) {
    struct stat st;
    if (stat(img_path, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0) fail("selected image not on card");
    if (st.st_size > MAX_IMAGE) fail("image too large for MainOS partition");
    unsigned char hdr[96];
    int fd = open(img_path, O_RDONLY);
    if (fd < 0 || read(fd, hdr, sizeof hdr) != (ssize_t)sizeof hdr) { close(fd); fail("cannot read image"); }
    close(fd);
    if (memcmp(hdr, "hsqs", 4)) fail("not a SquashFS image");
    /* Version field at offset 28 must be 4 (little-endian). */
    unsigned char v[4];
    memcpy(v, hdr + 28, 4);
    if (!(v[0] == 4 && v[1] == 0 && v[2] == 0 && v[3] == 0)) fail("not SquashFS version 4");
    logline("image %s size %lld bytes, SquashFS 4.0 header OK", img_path, (long long)st.st_size);
    return st.st_size;
}

/* Draw the flashing screen. The "FLASHING" word blinks (AMBER <-> dark) via a
 * background thread while the blocking erase/write runs, so the user sees it
 * pulse during the whole operation. */
static volatile int g_flash_on = 1;
static volatile int g_flash_active = 0;

static void draw_flash(void) {
    screen_clear();
    screen_text(180, 90, 3, GREEN, "CUSTOM OS");
    screen_text(180, 140, 3, g_flash_on ? AMBER : DARK_BLINK, "FLASHING");
    screen_text(180, 190, 2, MUTED, "DO NOT POWER OFF");
    screen_text(180, 240, 2, MUTED, "WRITING MAINOS");
    screen_show(1);
}

static void *flash_blink_thread(void *unused) {
    (void)unused;
    while (g_flash_active) {
        g_flash_on = !g_flash_on;
        draw_flash();
        usleep(400 * 1000);
    }
    return NULL;
}

static pid_t g_blink_tid = 0;
static void flash_start(void) {
    g_flash_on = 1;
    g_flash_active = 1;
    pthread_t tid;
    if (pthread_create(&tid, NULL, flash_blink_thread, NULL) == 0) g_blink_tid = (pid_t)tid;
    draw_flash();
}
static void flash_stop(void) {
    g_flash_active = 0;
    if (g_blink_tid) { pthread_join((pthread_t)g_blink_tid, NULL); g_blink_tid = 0; }
    draw_flash();
}

int main(int argc, char **argv) {
    int preview = argc == 2 && !strcmp(argv[1], "--preview");

    if (preview) {
        /* Render the install screen to stdout as a PPM for documentation. */
        screen_clear();
        screen_text(180, 100, 3, GREEN, "CUSTOM OS");
        screen_text(180, 150, 2, WHITE, "INSTALLER");
        screen_text(180, 205, 2, MUTED, "MOUNTING CARD");
        return screen_preview();
    }

    /* Blank the physical framebuffer FIRST, before any slow work, so the
     * previous boot's stale frame never lingers while we mount the card. */
    fb_clear();
    logline("=== recovery-ui started ===");

    /* Initial screen. */
    screen_clear();
    screen_text(180, 100, 3, GREEN, "CUSTOM OS");
    screen_text(180, 150, 2, WHITE, "INSTALLER");
    screen_text(180, 205, 2, MUTED, "MOUNTING CARD");
    screen_show(1);

    if (mount_sdcard() != 0) fail("no SD card with selected image");
    /* Card is mounted: open the log on it so every later step is recorded and
     * survives the flash and reboot. */
    logf = fopen(LOG, "w");
    if (logf) setvbuf(logf, NULL, _IONBF, 0);
    logline("SD card mounted; log at %s", LOG);

    /* Resolve WHICH image the user selected in MainOS. The app wrote a
     * card-relative path to install-file-selection.txt before rebooting; we
     * resolve it against our own /tmp/sdcard mount. Without the file we fall
     * back to the legacy rootfs.squashfs default. */
    apply_selection();

    long long size = validate_image();

    /* Capture the real on-device /proc/mtd so the format and names are visible
     * in the log, then resolve via FiiO's proven helper. */
    dump_proc_mtd();
    char rootfs_dev[32], ota_dev[32];
    if (mtd_dev("rootfs", rootfs_dev, sizeof rootfs_dev)) fail("rootfs partition not found");
    if (mtd_dev("ota", ota_dev, sizeof ota_dev)) fail("ota partition not found");
    logline("target %s, ota flag %s", rootfs_dev, ota_dev);

    pid_t wd = feed_watchdog();

    /* Erase + write MainOS. Blink the screen during. The write is done in
     * 1 MiB chunks with nandwrite so we can log real progress to the card. */
    logline("erasing %s", rootfs_dev);
    flash_start();   /* begin blinking FLASHING for the whole erase+write */
    char cmd[256];
    /* flash_erase prints its own progress to stderr; record it on the card. */
    snprintf(cmd, sizeof cmd, "flash_erase %s 0 0 2>>%s", rootfs_dev, LOG);
    if (run(cmd) != 0) { stop_watchdog(wd); fail("flash_erase failed"); }
    logline("erase complete");

    /* Write the whole image in a single nandwrite so bad-block skipping works
     * across the entire image (same as FiiO's own flow). nandwrite prints
     * live progress to stderr; we tee that into the SD-card log so the write
     * progress is recorded throughout. */
    logline("writing image to %s (%lld bytes)", rootfs_dev, size);
    {
        /* Run nandwrite, appending its progress output to the card log. The
         * progress lines (page/block writes) land in disc-recovery.log. The
         * image path is quoted so a filename with spaces is handled. */
        char wcmd[384];
        snprintf(wcmd, sizeof wcmd,
                 "nandwrite -m -p --input-size=%lld %s \"%s\" 2>>%s",
                 size, rootfs_dev, img_path, LOG);
        int rc = run(wcmd);
        if (rc != 0) { stop_watchdog(wd); fail("nandwrite failed"); }
    }
    run("sync");
    flash_stop();    /* erase+write done; stop the FLASHING blink */
    logline("write complete, %lld bytes written", size);

    /* Verify readback head + tail against the source. */
    logline("verifying readback");
    screen_clear();
    screen_text(180, 120, 3, GREEN, "VERIFYING");
    screen_text(180, 180, 2, MUTED, "READBACK CHECK");
    screen_show(1);

    char verify_cmd[560];
    /* Head */
    snprintf(verify_cmd, sizeof verify_cmd,
             "A=$(dd if=\"%s\" bs=1 count=%d 2>/dev/null | sha256sum | awk '{print $1}'); "
             "B=$(nanddump -s 0 -l %d -a %s 2>/dev/null | sha256sum | awk '{print $1}'); "
             "[ -n \"$A\" ] && [ \"$A\" = \"$B\" ]",
             img_path, VERIFY, VERIFY, rootfs_dev);
    if (run(verify_cmd) != 0) { stop_watchdog(wd); fail("readback mismatch (head)"); }
    logline("head readback OK");

    long long tail_off = size - VERIFY;
    if (tail_off < 0) tail_off = 0;
    snprintf(verify_cmd, sizeof verify_cmd,
             "A=$(dd if=\"%s\" bs=1 skip=%lld count=%d 2>/dev/null | sha256sum | awk '{print $1}'); "
             "B=$(nanddump -s %lld -l %d -a %s 2>/dev/null | sha256sum | awk '{print $1}'); "
             "[ -n \"$A\" ] && [ \"$A\" = \"$B\" ]",
             img_path, tail_off, VERIFY, tail_off, VERIFY, rootfs_dev);
    if (run(verify_cmd) != 0) { stop_watchdog(wd); fail("readback mismatch (tail)"); }
    logline("tail readback OK");

    /* The selected image flashed and verified cleanly. Remove the selection
     * file so a later boot never re-flashes a stale selection; the MainOS app
     * writes a fresh one for each install. */
    if (remove(SELECTION) == 0) logline("selection file removed after readback OK");
    else logline("could not remove selection file: %s", strerror(errno));
    run("sync");

    /* Flip the boot flag back to MainOS: write "ota:kernel" to the ota mtd. */
    logline("flipping boot flag to MainOS");
    snprintf(cmd, sizeof cmd, "flash_erase %s 0 1", ota_dev);
    if (run(cmd) != 0) { stop_watchdog(wd); fail("cannot erase ota flag"); }
    snprintf(cmd, sizeof cmd, "printf '%%-256s' 'ota:kernel' | nandwrite -s 0 -p %s -", ota_dev);
    if (run(cmd) != 0) { stop_watchdog(wd); fail("cannot write boot flag"); }

    stop_watchdog(wd);
    run("sync");
    if (logf) fclose(logf);

    /* Done. */
    screen_clear();
    screen_text(180, 110, 3, GREEN, "DONE");
    screen_text(180, 170, 2, WHITE, "REBOOTING");
    screen_text(180, 220, 2, MUTED, "MAINOS INSTALL OK");
    screen_show(1);
    sleep(2);
    logline("INSTALL OK, rebooting into MainOS");
    run("reboot -f");
    return 0;
}