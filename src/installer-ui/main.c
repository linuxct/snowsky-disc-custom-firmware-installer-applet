#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <sys/reboot.h>
#include "installer.h"
#include "panel.h"
#include "card.h"
#include "storage.h"
#include "platform.h"

enum choice { FIRMWARE, SDCR_ONLY, REBOOT_SDCR, RESTORE_STOCK, SAVE_SPL, ABOUT, EXIT_APP };
_Static_assert(EXIT_APP < ROWS, "All installer actions must fit on the home screen");
struct home {
    struct page page;
    enum choice action[ROWS];
};

static void add_action(struct home *menu, enum choice action, const char *label, enum row_icon icon) {
    int i = menu->page.count++;
    menu->action[i] = action;
    menu->page.row[i] = label;
    menu->page.icon[i] = icon;
}

static struct home home_page(int authenticated, int backup) {
    struct home menu = {.page = {.title = "CFW Installer", .live_status = 1,
        .message = authenticated ? "SDCR verified" : "SDCR unverified or outdated"}};
    add_action(&menu, FIRMWARE, "Install firmware", INSTALL_ICON);
    add_action(&menu, SDCR_ONLY, "Install SDCR", SPL_ICON);
    if (authenticated) add_action(&menu, REBOOT_SDCR, "Reboot to recovery", REBOOT_ICON);
    if (backup) add_action(&menu, RESTORE_STOCK, "Restore stock", RESTORE_ICON);
    add_action(&menu, SAVE_SPL, "Backup SPL", BACKUP_ICON);
    add_action(&menu, ABOUT, "About", ADVANCED_ICON);
    add_action(&menu, EXIT_APP, "Exit", BACK_ICON);
    /* The seven-row layout uses the subtitle line for the first action. */
    if (menu.page.count == 7) {
        menu.page.footer = menu.page.message;
        menu.page.message = NULL;
    }
    return menu;
}

static void about(void) {
    const struct page p = {
        .title = "About", .message = "Disc CFW Installer",
        .detail = "Install custom firmware\nand SDCR on your\nSNOWSKY DISC.",
        .footer = "Made by linuxct",
        .count = 1, .row = {"Back"}, .icon = {BACK_ICON}
    };
    select_page(&p, 0);
}

static void notice(const char *title, const char *text, int error) {
    const struct page p = {.title = title, .message = text, .error = error,
        .count = 1, .row = {"Back"}, .icon = {BACK_ICON}, .footer = error ? "See disc-install.log" : NULL};
    select_page(&p, 0);
}

static struct page approval(const char *title, const char *text, const char *warning,
                            const char *digest, const char *action) {
    return (struct page){.title = title, .message = text, .warning = warning, .digest = digest,
        .row = {"Cancel", action}, .icon = {CANCEL_ICON, CHECK_ICON}, .count = 2, .confirm = 1};
}

/* The request format names only the SD root and the applet folder. Keep
 * the picker to those locations; never display one name and arm another. */
enum { MAX_IMAGES = 128 };
static struct card_entry images[MAX_IMAGES + 1];
static struct card_entry local[MAX_IMAGES];

static int by_name(const void *a, const void *b) {
    const struct card_entry *x = a, *y = b;
    int cmp = strcasecmp(x->name, y->name);
    return cmp ? cmp : strcmp(x->name, y->name);
}

static const char *scan(struct listing *list, const char *folder) {
    int fd = card_folder(folder, strlen(folder));
    if (fd < 0) return "Cannot open SD folder";
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return "Cannot read SD folder"; }
    const char *err = NULL;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(dir);
        if (!e) {
            if (errno) err = "Cannot read SD folder";
            break;
        }
        const char *s = e->d_name, *ext = strrchr(s, '.');
        if (*s == '.' || !ext || strcasecmp(ext, ".squashfs") || !strcasecmp(s, RECOVERY_IMG) ||
            (!*folder && !strcasecmp(s, RETRY_IMG))) continue;
        struct stat st;
        if (fstatat(fd, s, &st, AT_SYMLINK_NOFOLLOW)) { err = "Check SD card"; break; }
        if (!S_ISREG(st.st_mode)) continue;
        if (list->count == MAX_IMAGES) { err = "Too many firmware images"; break; }
        struct card_entry *entry = &list->entries[list->count++];
        strcpy(entry->name, s);
        entry->folder = 0;
    }
    closedir(dir);
    qsort(list->entries, list->count, sizeof *list->entries, by_name);
    return err;
}

enum { PATH_BYTES = sizeof CARD + sizeof APP_FOLDER + NAME_MAX + 2 };

/* An empty path means no custom image, not cancellation. */
static const char *pick(char path[PATH_BYTES], int *cancelled, int preview) {
    struct listing app = {.entries = local}, root = {.entries = images + 1};
    const char *err = scan(&root, "");
    if (!err) err = scan(&app, APP_FOLDER);
    if (err || !(app.count + root.count)) return err;

    /* Only custom images use SDCR. Consent is per attempt, and is not
     * approval to write the firmware selected on the following screens. */
    if (!preview) {
        const struct page consent = approval("Custom recovery", "We'll install SDCR on your DISC.",
            "SDCR is needed to install your\nfirmware. You can open it again\nlater, or remove it if you wish to.",
            NULL, "I agree");
        if (select_page(&consent, 0) != 1) {
            *cancelled = 1;
            return NULL;
        }
    }
    int in_app = !root.count;
    int index = 0;
    if (app.count + root.count > 1 && !preview) {
        if (app.count) {
            images[0] = (struct card_entry){.name = APP_FOLDER, .folder = 1};
            root.entries = images;
            ++root.count;
        }
        in_app = 0;
        for (;;) {
            const struct listing *list = in_app ? &app : &root;
            const struct page p = {.title = "Firmware", .message = in_app ? APP_FOLDER : "",
                                   .files = list, .count = list->count + 1};
            int row = select_page(&p, 1);
            if (row < 0 || (!row && !in_app)) { *cancelled = 1; return NULL; }
            if (!row) { in_app = 0; continue; }
            if (list->entries[row - 1].folder) { in_app = 1; continue; }
            index = row - 1;
            break;
        }
    }
    const char *name = (in_app ? app.entries : root.entries)[index].name;
    if (strchr(name, '\\') || strlen(name) + (in_app ? sizeof APP_FOLDER : 0) >= REQUEST_PATH_BYTES)
        return "Shorten the firmware filename";
    snprintf(path, PATH_BYTES, "%s/%s", in_app ? "." : CARD, name);
    return NULL;
}

struct selection {
    const char *path;
    struct image recovery, os;
};

static const char *review(void *arg) {
    struct selection *s = arg;
    const char *err = open_main_image(&s->os, s->path);
    if (!err) err = image_check_boot(&s->os, 0);
    /* Run the same no-loop parser SDCR will run after reboot, too. */
    if (!err) err = inspect_main(s->os.fd, s->os.size, &s->os, 0);
    return err;
}

static const char *arm_firmware(void *arg) {
    struct selection *s = arg;
    const char *err = open_packaged_recovery(&s->recovery, 0);
    return err ? err : prepare_install(s->path, &s->os, &s->recovery);
}

static const char *restart_player(const char *destination) {
    view_busy("Rebooting", destination);
    sync();
    reboot(RB_AUTOBOOT);
    return "Reboot failed. Restart player";
}

struct ota_file { const char *path; struct versions target; };
static const char *check_ota(void *arg) {
    struct ota_file *file = arg;
    return verify_ota(file->path, &file->target);
}

/* Signed FiiO packages remain staged for Settings, never passed to SDCR. */
static const char *signed_ota(const struct versions *now, int preview) {
    struct stat source;
    struct ota_file file = {.path = find_ota(&source)};
    if (!file.path) return "Put a .squashfs image at the SD root or in the app folder";
    if (now->recovery < 0) return "Unknown recovery version";
    const char *err = preview ? check_ota(&file) : busy("Signed OTA", "Checking signatures", check_ota, &file);
    if (err) return err;
    if (file.target.main_os < now->main_os || file.target.recovery < now->recovery)
        return "Downgrade blocked";
    char versions[80];
    snprintf(versions, sizeof versions, "OS %d to %d · Recovery %d to %d", now->main_os,
             file.target.main_os, now->recovery, file.target.recovery);
    struct page p = approval("Signed OTA", versions, "Move ZIP to SD root?", NULL, "Stage ZIP");
    if (preview) return panel_preview(&p) ? "Preview failed" : NULL;
    err = card_status(&source);
    if (err || select_page(&p, 0) != 1) return err;
    err = stage_ota(file.path, &source, file.target.main_os);
    if (!err) notice("ZIP staged", "In Settings, open System Update and select Local Update", 0);
    return err;
}

static const char *firmware(const struct versions *now, int preview) {
    char path[PATH_BYTES] = "", sha[65];
    int cancelled = 0;
    const char *err = pick(path, &cancelled, preview);
    if (err || cancelled) return err;
    if (!*path) return signed_ota(now, preview);
    static struct selection s;
    s.path = path;
    s.os.fd = s.recovery.fd = -1;
    if (preview) {
        err = open_packaged_recovery(&s.recovery, 1);
        if (!err) err = open_main_image(&s.os, path);
        if (!err) err = image_check_header(&s.os);
    } else err = busy("Checking image", "Verifying MainOS", review, &s);
    int armed = 0;
    if (!err) {
        sha_text(s.os.sha, sha);
        struct page p = approval("Firmware", strrchr(path, '/') + 1,
                                 "Replaces Recovery & MainOS", sha, "Install firmware");
        if (preview) {
            if (panel_preview(&p)) err = "Preview failed";
        } else if (select_page(&p, 0) == 1) {
            dlog("Installing %s sha256=%s", path, sha);
            err = busy("Installing SDCR", "Writing and verifying Recovery", arm_firmware, &s);
            armed = !err;
        }
    }
    if (s.os.fd >= 0) close(s.os.fd);
    if (s.recovery.fd >= 0) close(s.recovery.fd);
    if (!armed) return err;
    dlog("SDCR verified; MainOS installation armed");
    return restart_player("SDCR will install MainOS");
}

static const char *save_spl_task(void *arg) {
    return export_spl(arg);
}

static void backup_spl(void) {
    struct page p = approval("Backup SPL", "Save 2 MiB to SD/backup/SPL",
                             "No changes to the player.\nUnknown SPLs can't be restored.",
                             NULL, "Save backup");
    if (select_page(&p, 0) != 1) return;
    char relative[BACKUP_PATH];
    const char *err = busy("Backing up SPL", "Reading and verifying the copy", save_spl_task, relative);
    if (err) {
        dlog("SPL backup stopped: %s", err);
        notice("Backup failed", err, 1);
        return;
    }
    dlog("SPL backup verified: %s", relative);
    char files[BACKUP_PATH + 64];
    snprintf(files, sizeof files, "%s\nKeep the SHA-256 file with it.", strrchr(relative, '/') + 1);
    p = (struct page){.title = "SPL saved", .message = "SD/backup/SPL", .warning = files,
                      .count = 1, .row = {"Back"}, .icon = {BACK_ICON}};
    select_page(&p, 0);
}

static const char *recovery_task(void *arg) {
    switch (*(enum choice *)arg) {
    case SDCR_ONLY: {
        struct image recovery;
        const char *err = open_packaged_recovery(&recovery, 0);
        if (err) return err;
        err = reinstall_recovery(&recovery);
        close(recovery.fd);
        return err;
    }
    case REBOOT_SDCR: return boot_sdcr();
    case RESTORE_STOCK: return restore_recovery();
    default: return "Invalid operation";
    }
}

static const char *authenticate(void *arg) {
    *(int *)arg = stock_backup_available();
    return check_sdcr();
}

static const char *recovery_choice(enum choice action) {
    struct page p;
    const char *title, *message;
    if (action == SDCR_ONLY) {
        p = approval("Install SDCR", "Recovery kernel and filesystem", "MainOS and SPL unchanged",
                     PACKAGED_RECOVERY_SHA, "Install SDCR");
        title = "Installing SDCR";
        message = "Writing and verifying Recovery";
    } else if (action == RESTORE_STOCK) {
        p = approval("Restore stock", "Stock kernel and Recovery", "MainOS and SPL unchanged",
                     STOCK_SHA, "Restore stock");
        title = "Restoring";
        message = "Verifying stock Recovery";
    } else {
        p = approval("Reboot", "Open the SDCR menu?", "No firmware will be installed", NULL, "Reboot to SDCR");
        p.icon[1] = RESTART_ICON;
        title = "Checking SDCR";
        message = "Verifying installed Recovery";
    }
    if (select_page(&p, 0) != 1) return NULL;
    dlog("%s: %s", title, message);
    const char *err = busy(title, message, recovery_task, &action);
    if (err) return err;
    if (action == SDCR_ONLY) {
        dlog("SDCR installed and verified; no firmware request");
        notice("SDCR installed", "Recovery verified. MainOS and SPL are unchanged.", 0);
        return NULL;
    }
    dlog("%s: verified; rebooting", title);
    return restart_player(action == RESTORE_STOCK ? "Starting MainOS" : "Opening SDCR");
}

static int run(const struct versions *now) {
    int recheck = 1, authenticated = 0, backup = 0;
    while (platform_ready()) {
        if (recheck) {
            const char *err = busy("Checking SDCR", "Checking Recovery and backups", authenticate, &backup);
            authenticated = !err;
            dlog("Installed SDCR: %s", err ? err : "verified");
            recheck = 0;
        }
        struct home menu = home_page(authenticated, backup);
        int row = select_page(&menu.page, 0);
        if (row < 0) return 1;
        enum choice action = menu.action[row];
        if (action == EXIT_APP) return 0;
        if (action == SAVE_SPL) {
            backup_spl();
            continue;
        }
        if (action == ABOUT) {
            about();
            continue;
        }
        const char *err = action == FIRMWARE ? firmware(now, 0) : recovery_choice(action);
        if (err) {
            dlog("Stopped: %s", err);
            notice("Stopped", err, 1);
        }
        recheck = action == SDCR_ONLY || err != NULL;
    }
    return 1;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--check")) return check_file(argv[2]);
    int preview = argc == 2 && !strcmp(argv[1], "--preview");
    if (argc != 1 && !preview) return 1;
    struct versions now;
    if (panel_open(preview)) {
        if (!preview) dlog("Cannot open installer display or buttons");
        panel_close();
        return 1;
    }
    int rc = 1;
    if (!current_version(&now) || chdir(CARD "/" APP_FOLDER)) {
        if (!preview) notice("Stopped", "Open the app from its folder at the DISC SD card root", 1);
    } else if (preview) {
        const char *err = firmware(&now, 1);
        if (err) fprintf(stderr, "%s\n", err);
        rc = err != NULL;
    } else {
        dlog("=== CFW Installer: SDCR %s ===", PACKAGED_RECOVERY_SHA);
        rc = run(&now);
    }
    panel_close();
    return rc;
}
