/* Link the applet against the real LVGL, framebuffer, image validator and
 * card code. Substitute key edges and the privileged device boundary only. */
#define main app_main
#include "../src/installer-ui/main.c"
#undef main
#include <assert.h>
#include <lvgl/lvgl.h>

static const char *keys, *selected;
static int trusted, installs, boots, flashes, restores, reboots, lose_trust;
static int exports;
static const char *export_error;
static const char *shots[] = {"home", "verified", "root", "folder", "firmware", "approve",
                              "install-sdcr", "reboot", "restore", "rejected",
                              "about", "consent", "agree", "restore-menu", "backup-spl", "spl-saved",
                              "spl-error", "backup-menu"};

static void snapshot(int id) {
    char path[96];
    snprintf(path, sizeof path, "/tmp/%s.bgra", shots[id]);
    int fd = open("/dev/fb0", O_RDONLY);
    FILE *f = fopen(path, "wb");
    uint32_t line[360];
    assert(fd >= 0 && f);
    for (int i = 359; i >= 0; --i) {
        assert(pread(fd, line, sizeof line, i * sizeof line) == sizeof line);
        for (int j = 359; j >= 0; --j) assert(fwrite(line + j, 4, 1, f) == 1);
    }
    assert(!close(fd) && !fclose(f));
}

enum key __real_platform_poll(void);

/* Exercise the shared input gate with the real applet framebuffer and
 * the harness's GPIO files, not the scripted menu edges below. */
static enum key poll_after(unsigned ms) {
    lv_tick_inc(ms);
    return __real_platform_poll();
}

static void held_buttons(void) {
    struct home menu = home_page(0, 0);
    view_show(&menu.page, 0);
    platform_release();
    lv_refr_now(NULL);
    assert(poll_after(0) == NAV_NONE && poll_after(100) == NAV_NONE);
    const enum key actions[] = {NAV_PREV, NAV_NEXT, NAV_SELECT};
    for (int i = 0; i < 3; ++i) {
        char path[32];
        snprintf(path, sizeof path, "/tmp/button%d", 45 + i);
        int fd = open(path, O_WRONLY);
        assert(fd >= 0 && pwrite(fd, "0", 1, 0) == 1);
        assert(poll_after(0) == NAV_NONE && poll_after(40) == actions[i]);
        if (actions[i] == NAV_SELECT) {
            assert(poll_after(2000) == NAV_NONE);
            platform_release();
            lv_refr_now(NULL);
            assert(poll_after(10) == NAV_NONE && poll_after(2000) == NAV_NONE);
        } else {
            assert(poll_after(300) == NAV_NONE && poll_after(200) == actions[i]);
            assert(poll_after(100) == NAV_NONE && poll_after(80) == actions[i]);
        }
        assert(pwrite(fd, "1", 1, 0) == 1 && !close(fd));
        assert(poll_after(0) == NAV_NONE && poll_after(100) == NAV_NONE);
    }
}

enum key __wrap_platform_poll(void) {
    assert(__real_platform_poll() != NAV_LOST);
    char key = *keys++;
    switch (key) {
    case 'u': return NAV_PREV;
    case 'd': return NAV_NEXT;
    case 'p': return NAV_SELECT;
    case 't': lv_tick_inc(45000); break;
    case '!': lose_trust = 1; break;
    default:
        if (key >= '0' && key <= '9') snapshot(key - '0');
        else { assert(key >= 'A' && key <= 'H'); snapshot(10 + key - 'A'); }
    }
    return NAV_NONE;
}

static void identity(const char *path, uint64_t size, const char *sha) {
    char hex[65];
    struct image image;
    assert(!image_open(&image, path, size));
    sha_text(image.sha, hex);
    assert(size == image.size && !strcmp(sha, hex) && !close(image.fd));
}
const char *__wrap_check_sdcr(void) {
    return trusted ? NULL : "Recovery SHA-256 mismatch";
}
const char *__wrap_boot_sdcr(void) {
    ++boots;
    if (lose_trust) trusted = 0;
    return trusted ? NULL : "Recovery SHA-256 mismatch";
}
const char *__wrap_image_check_boot(const struct image *img, int recovery) {
    if (recovery) assert(img->size == PACKAGED_RECOVERY_SIZE);
    return image_check_header(img);
}
const char *__wrap_reinstall_recovery(const struct image *img) {
    assert(img->size == PACKAGED_RECOVERY_SIZE);
    ++installs;
    trusted = 1;
    return NULL;
}
const char *__wrap_prepare_install(const char *path, const struct image *os, const struct image *sdcr) {
    assert(selected && !strcmp(path, selected) && sdcr->size == PACKAGED_RECOVERY_SIZE);
    struct stat expected, actual;
    assert(!stat(selected, &expected) && !fstat(os->fd, &actual) && expected.st_ino == actual.st_ino);
    ++flashes;
    return "Simulated write failure";
}
const char *__wrap_restore_recovery(void) { ++restores; return "Backup rejected"; }
const char *__wrap_export_spl(char *relative) {
    ++exports;
    if (export_error) return export_error;
    strcpy(relative, "backup/SPL/2026-12-22T09-54-00Z.bin");
    return NULL;
}
int __wrap_reboot(int how) { assert(how == RB_AUTOBOOT); ++reboots; return -1; }

static void drive(const char *events) {
    keys = events;
    struct versions now = {.main_os = 273, .recovery = 18};
    assert(!run(&now) && !*keys);
}

int main(void) {
    assert(!chdir(CARD "/" APP_FOLDER) && !panel_open(0));
    identity(RECOVERY_IMG, PACKAGED_RECOVERY_SIZE, PACKAGED_RECOVERY_SHA);
    identity(RECOVERY_KERNEL_IMG, PACKAGED_KERNEL_SIZE, PACKAGED_KERNEL_SHA);
    assert(access("stock-recovery-kernel.bin", F_OK) && errno == ENOENT);
    held_buttons();
    /* Even with no SDCR files on the card, Backup SPL is available.
     * Cancel and timeout must not dispatch the worker or any install. */
    assert(!rename(RECOVERY_IMG, "/tmp/rootfs") && !rename(RECOVERY_KERNEL_IMG, "/tmp/kernel"));
    drive("0dddpApup");
    drive("ddpEpup");
    drive("ddpdtup");
    assert(!exports);
    export_error = "Install pending or unreadable";
    drive("ddpdpGpup");
    export_error = NULL;
    drive("ddpdpFpup");
    assert(exports == 2 && !trusted && !installs && !boots && !flashes && !restores && !reboots);
    assert(!rename("/tmp/rootfs", RECOVERY_IMG) && !rename("/tmp/kernel", RECOVERY_KERNEL_IMG));
    drive("pBpup");   /* Cancel the recovery warning. */
    drive("pdCtup");  /* Timing out with I agree focused is still Cancel. */
    assert(!installs && !boots && !flashes && !restores && !reboots);
    drive("dp6dp" "p" "1up");
    assert(installs == 1 && trusted && !boots && !flashes && !reboots);
    drive("ddp7pup");
    drive("ddpdtup");
    assert(!boots && !reboots);
    drive("ddpd!p9pup");
    assert(!trusted && boots == 1 && !reboots);
    trusted = 1;
    lose_trust = 0;
    drive("ddpdp" "pup");
    assert(boots == 2 && reboots == 1 && !flashes);
    /* The duplicate filename in the other folder must not win. */
    selected = "./MainOS.squashfs";
    drive("pdp" "2p3p4d5p" "pup");
    selected = CARD "/MainOS.squashfs";
    drive("pdp" "dpdp" "pup");
    assert(flashes == 2 && reboots == 1);
    drive("pdp" "pupupup"); /* Folder -> parent -> menu -> Exit. */
    assert(!unlink("MainOS.squashfs"));
    drive("pdp" "pup"); /* Agree to SDCR, then cancel the single image. */
    assert(flashes == 2 && installs == 1 && reboots == 1);
    assert(!stock_backup_available());
    int fd = open(BACKUP, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && !close(fd) && !stock_backup_available());
    assert(!rename("/tmp/backup", CARD "/backup") && stock_backup_available());
    drive("ddddHpdp" "pup");
    assert(exports == 3 && !restores && installs == 1 && flashes == 2 && reboots == 1);
    drive("dddDp8dp" "pup");
    assert(restores == 1 && reboots == 1);
    assert(!truncate(RECOVERY_IMG, PACKAGED_RECOVERY_SIZE - 1));
    struct image bad;
    const char *err = open_packaged_recovery(&bad, 0);
    assert(err && !strcmp(err, "Wrong recovery image") && bad.fd == -1);
    panel_close();
    puts("MIPS applet: About, SDCR consent, selection, cancellation, timeout, lost trust, recovery only, reboot and restore passed");
    return 0;
}
