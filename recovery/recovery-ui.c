#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../ui.h"
#include "../device.h"
#include "../gpio.h"
#include "../session.h"

enum { STOCK_BOOT = 42 };

static int mounted;
static int restoring;
static pid_t worker;

static void draw_install(int bright) {
    screen_clear();
    screen_text(180, 90, 3, GREEN, "CUSTOM OS");
    screen_text(180, 140, 3, bright ? AMBER : MUTED, restoring ? "RESTORING" : "INSTALLING");
    screen_text(180, 190, 2, AMBER, "DO NOT POWER OFF");
    screen_text(180, 240, 2, MUTED, restoring ? "PREVIOUS MAINOS" : "CHECKING AND WRITING");
}

static void draw_failure(const char *error, const char *status, const char *action) {
    screen_clear();
    screen_text(180, 76, 3, RED, "STOPPED");
    draw_error_text(128, error);
    screen_text(180, 184, 2, MUTED, status);
    screen_text(180, 235, 2, AMBER, action);
}

/* The v18 kernel describes x2000-key but the supplied sr11-keys module
 * targets another board. Prefer the actual DISC input device when present. */
static int open_keys(void) {
    DIR *dir = opendir("/dev/input");
    if (!dir) return -1;
    struct dirent *entry;
    int fd = -1;
    while ((entry = readdir(dir))) {
        if (strncmp(entry->d_name, "event", 5)) continue;
        fd = openat(dirfd(dir), entry->d_name, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        char name[64] = {0};
        if (ioctl(fd, EVIOCGNAME(sizeof name - 1), name) > 0 &&
            !strcmp(name, "x2000_key")) break;
        close(fd);
        fd = -1;
    }
    closedir(dir);
    return fd;
}

/* DISC play-key and vol-up-key are GPB15 and GPB13, active low.
 * Claim only unowned inputs and release them before installing. */
#define PLAY_PIN "47"
#define UP_PIN "45"

static int open_button(const char *number) {
    if (gpio_write("/sys/class/gpio/export", number)) return -1;
    char path[64];
    snprintf(path, sizeof path, "/sys/class/gpio/gpio%s/direction", number);
    int fd = -1;
    if (!gpio_write(path, "in")) {
        snprintf(path, sizeof path, "/sys/class/gpio/gpio%s/value", number);
        fd = open(path, O_RDONLY | O_CLOEXEC);
    }
    if (fd < 0) gpio_write("/sys/class/gpio/unexport", number);
    return fd;
}

/* Nonblocking: even a successfully opened input device may stay silent. */
enum { PRESS_PLAY = 1, PRESS_UP = 2 };

static int button_pressed(int fd, int gpio, int *samples, int allow_up) {
    if (!gpio) {
        struct input_event ev;
        ssize_t n = read(fd, &ev, sizeof ev);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
        if (n != sizeof ev) return -1;
        if (ev.type != EV_KEY || ev.value != 1) return 0;
        if (ev.code == 250) return PRESS_PLAY;
        return allow_up && ev.code == 251 ? PRESS_UP : 0;
    }
    char level;
    if (pread(fd, &level, 1, 0) != 1 || (level != '0' && level != '1')) return -1;
    /* Require two released samples, then two pressed. Ignore a held key. */
    if (level == '1') *samples = *samples ? 2 : 1;
    else if (*samples < 2) *samples = 0;
    else if (++*samples == 4) return 1;
    return 0;
}

static void close_keys(int fd, const char *pin) {
    if (fd < 0) return;
    close(fd);
    if (pin) gpio_write("/sys/class/gpio/unexport", pin);
}

/* A separate process keeps the watchdog alive even while MTD ioctls block.
 * It owns the display until waitpid; no shared framebuffer or pthread state. */
static int start_worker(void) {
    if (system("/usr/bin/cmd_watchdog start 60000") ||
        system("/usr/bin/cmd_watchdog feed")) return -1;
    pid_t parent = getpid();
    worker = fork();
    if (worker < 0) return -1;
    if (!worker) {
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent) _exit(1);
        for (unsigned tick = 0;; tick++) {
            draw_install((tick & 1) == 0);
            screen_show(1);
            usleep(400000);
            if (tick % 10 == 9 && system("/usr/bin/cmd_watchdog feed")) _exit(1);
        }
    }
    return 0;
}

static void stop_worker(void) {
    if (worker > 0) {
        kill(worker, SIGKILL);
        while (waitpid(worker, NULL, 0) < 0 && errno == EINTR) {}
        worker = 0;
    }
    system("/usr/bin/cmd_watchdog stop");
}

static int mount_device(const char *dev) {
    struct stat st;
    if (stat(dev, &st) || !S_ISBLK(st.st_mode)) return -1;
    const char *types[] = { "exfat", "vfat", "ext4", "ntfs" };
    unsigned long flags = MS_NODEV | MS_NOSUID | MS_NOEXEC;
    for (unsigned i = 0; i < sizeof types / sizeof types[0]; i++) {
        if (i < 2 && !mount(dev, CARD, types[i], flags, "iocharset=utf8")) return 0;
        if (!mount(dev, CARD, types[i], flags, NULL)) return 0;
    }
    return -1;
}

static const char *card_device(void) {
    struct stat st;
    if (!stat("/dev/mmcblk0p1", &st) && S_ISBLK(st.st_mode)) return "/dev/mmcblk0p1";
    if (!stat("/dev/sda1", &st) && S_ISBLK(st.st_mode)) return "/dev/sda1";
    return NULL;
}

static int unmount_card(void) {
    if (!umount(CARD)) return 0;
    /* A card pulled during I/O may already be gone. All image and log
     * descriptors have been closed; discard the old mount before retry. */
    return umount2(CARD, MNT_DETACH);
}

static int consume_retry_token(const char *device) {
    if (mkdir(CARD, 0755) && errno != EEXIST) return 0;
    if (mount_device(device)) return 0;
    struct stat st;
    const char *token = CARD "/RETRY.TXT";
    int retry = !lstat(token, &st) && S_ISREG(st.st_mode) && !st.st_size && !unlink(token);
    return unmount_card() ? -1 : retry;
}

/* The card is unmounted while waiting. Require a fresh PLAY press or
 * observed removal AND a one-shot token. A card already in the slot,
 * an old retry file at boot or a disconnect alone cannot start a write. */
static int wait_retry(const char *error, int can_restore) {
    int fd = open_keys();
    int gpio = fd < 0;
    if (gpio) fd = open_button(PLAY_PIN);
    int up = gpio && can_restore && fd >= 0 ? open_button(UP_PIN) : -1;
    enum { INSERT, PRESENT, REMOVED } stage = INSERT;
    int samples = 0, up_samples = 0, absent = 0, redraw = 1, rc = -1;
    for (;;) {
        const char *device = card_device();
        if (device) {
            if (stage != PRESENT || absent) redraw = 1;
            absent = 0;
            if (stage == REMOVED) {
                int token = consume_retry_token(device);
                if (token) {
                    if (token > 0) rc = 0;
                    break;
                }
            }
            stage = PRESENT;
        } else if (stage == PRESENT) {
            if (!absent++) redraw = 1;
            if (absent == 40) stage = REMOVED;
        }
        if (redraw) {
            if (!device) {
                draw_failure(error, "INSERT SD THEN PLAY", "NEW: " RETRY_IMG);
                screen_text(180, 268, 2, MUTED, "NO KEY: RETRY.TXT");
            } else {
                if (can_restore && fd >= 0 && (!gpio || up >= 0)) {
                    screen_clear();
                    screen_text(180, 66, 3, RED, "STOPPED");
                    draw_error_text(118, error);
                    screen_text(180, 168, 2, MUTED, "SAFE TO REMOVE SD");
                    screen_text(180, 207, 2, AMBER, "PLAY: RETRY");
                    screen_text(180, 238, 2, AMBER, "VOL+: RESTORE");
                } else {
                    draw_failure(error, "SAFE TO REMOVE SD", fd < 0 ? "ADD EMPTY RETRY.TXT" : "PLAY: RETRY");
                }
                screen_text(180, 268, 2, MUTED, "NEW: " RETRY_IMG);
            }
            if (screen_show(1)) break;
            redraw = 0;
        }
        if (fd >= 0) {
            int play = button_pressed(fd, gpio, &samples, can_restore);
            if (!play && up >= 0) {
                int pressed = button_pressed(up, 1, &up_samples, 0);
                if (pressed < 0) {
                    close_keys(up, UP_PIN);
                    up = -1;
                    redraw = 1;
                } else if (pressed) play = PRESS_UP;
            }
            if (play > 0 && device) {
                rc = play;
                break;
            }
            if (play < 0) {
                close_keys(fd, gpio ? PLAY_PIN : NULL);
                fd = -1;
                redraw = 1;
            }
        }
        usleep(50000);
    }
    close_keys(fd, gpio ? PLAY_PIN : NULL);
    close_keys(up, UP_PIN);
    return rc;
}

static int show_confirmation(int restore) {
    screen_clear();
    screen_text(180, 47, 3, AMBER, restore ? "RESTORE?" : "NEW MAINOS");
    screen_text(180, 93, 2, WHITE, restore ? "PREVIOUS MAINOS" : RETRY_IMG);
    screen_text(180, 135, 2, MUTED, "CHECK SHA-256");
    draw_marquee(168);
    screen_text(180, 228, 2, AMBER, restore ? "PLAY: RESTORE" : "PLAY: USE IMAGE");
    screen_text(180, 268, 2, AMBER, "WAIT 45S: CANCEL");
    return screen_show(1);
}

/* Only a new physical PLAY press can approve the displayed digest.
 * The file is reopened and checked after confirmation, never before reuse. */
static int approve_image(const unsigned char digest[SHA_LEN], int restore) {
    char sha[65];
    sha_text(digest, sha);
    build_marquee(sha);
    if (show_confirmation(restore)) return 0;
    int fd = open_keys();
    int gpio = fd < 0;
    if (gpio) fd = open_button(PLAY_PIN);
    if (fd < 0) return 0;
    int samples = 0, play = 0;
    int remaining = marquee_ticks() * MARQUEE_STEP_MS;
    for (int elapsed = 0; elapsed < 45000; elapsed += 50) {
        usleep(50000);
        if (!card_device()) break;
        play = button_pressed(fd, gpio, &samples, 0);
        if (play) break;
        remaining -= 50;
        if (remaining <= 0) {
            advance_marquee();
            if (show_confirmation(restore)) break;
            remaining += marquee_ticks() * MARQUEE_STEP_MS;
        }
    }
    close_keys(fd, gpio ? PLAY_PIN : NULL);
    return play > 0;
}

static const char *mount_card(void) {
    if (mkdir(CARD, 0755) && errno != EEXIST) return "Cannot create SD mount";
    const char *device = card_device();
    if (!device || mount_device(device)) return "Cannot mount SD card";
    mounted = 1;
    /* Keep stderr live for the complete attempt, including the final status.
     * Logging failure never changes the durable request or the boot decision. */
    int log = open(CARD "/disc-recovery.log", O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW |
                   O_NONBLOCK | O_CLOEXEC, 0644);
    if (log >= 0 && log != STDERR_FILENO) {
        dup2(log, STDERR_FILENO);
        close(log);
    }
    static unsigned attempt;
    clearerr(stderr);
    fprintf(stderr, "Starting offline MainOS install: attempt=%u device=%s\n", ++attempt, device);
    if (start_worker()) return "Watchdog unavailable";
    return NULL;
}

static int stopped(const char *error) {
    draw_failure(error, "STAYING IN RECOVERY", "CHECK RECOVERY LOG");
    screen_show(1);
    return 1;
}

static int reboot_main(const char *title) {
    screen_clear();
    screen_text(180, 110, 3, GREEN, title);
    screen_text(180, 175, 2, WHITE, "REBOOTING INTO MAINOS");
    screen_show(1);
    sync();
    sleep(2);
    execl("/sbin/reboot", "reboot", "-f", (char *)NULL);
    return stopped("Reboot manually");
}

/* No SD token or timeout can authorize a return. A pre-erase retry uses
 * only the original, pinned image; it does not arm a replacement. */
static int wait_untouched(const char *error) {
    for (;;) {
        const char *power = check_power();
        if (power) {
            draw_failure(error, "MAINOS UNCHANGED", "CONNECT USB POWER");
            if (strcmp(error, power)) screen_text(180, 267, 2, MUTED, power);
            if (screen_show(1)) return -1;
            sleep(5);
            continue;
        }

        draw_failure(error, "MAINOS UNCHANGED", "PLAY: BOOT MAINOS");
        screen_text(180, 267, 2, MUTED, "VOL+: RETRY");
        if (screen_show(1)) return -1;
        /* Open after the message so a previous event cannot authorize either action. */
        int fd = open_keys();
        int gpio = fd < 0;
        if (gpio) fd = open_button(PLAY_PIN);
        int up = gpio ? open_button(UP_PIN) : -1;
        int failed = 0;
        if (gpio && (fd < 0 || up < 0)) {
            draw_failure(error, "MAINOS UNCHANGED", fd < 0 ? "PLAY INPUT UNAVAILABLE" : "PLAY: BOOT MAINOS");
            if (up >= 0) screen_text(180, 267, 2, MUTED, "VOL+: RETRY");
            failed = screen_show(1);
        }
        int press = 0, samples = 0, up_samples = 0;
        while (!failed && !press && (fd >= 0 || up >= 0)) {
            usleep(50000);
            if (fd >= 0) press = button_pressed(fd, gpio, &samples, 1);
            if (!press && up >= 0) {
                int retry = button_pressed(up, 1, &up_samples, 0);
                if (retry) press = retry < 0 ? -1 : PRESS_UP;
            }
        }
        close_keys(fd, gpio ? PLAY_PIN : NULL);
        close_keys(up, UP_PIN);
        if (failed) return -1;
        if (press > 0 && !check_power()) return press;
        if (press <= 0) sleep(2);
    }
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--preview")) {
        draw_install(1);
        return screen_preview();
    }
    if (argc == 2 && !strcmp(argv[1], "--preview-failure")) {
        draw_failure("Image changed on SD", "MAINOS UNCHANGED", "PLAY: BOOT MAINOS");
        return screen_preview();
    }
    if (argc != 1) return 1;
    const char *error = device_lock(1);
    if (error) return stopped(error);
    enum install_state state = install_state();
    if (state == NO_REQUEST) {
        device_unlock();
        return STOCK_BOOT;
    }
    fb_clear();
    if (state == INVALID_REQUEST) return stopped("Invalid install record");
    int console = dup(STDERR_FILENO);
    int retry = state != READY;
    struct retry_image choice = {0};
    error = state == CHECKING ? "Image check interrupted" : "Previous attempt stopped";
    for (;;) {
        if (retry && state != RUNNING) {
            int press = wait_untouched(error);
            if (press < 0) return 1;
            if (press == PRESS_PLAY) {
                const char *reason = cancel_install();
                return reason ? stopped(reason) : reboot_main("CANCELLED");
            }
        } else if (retry && choice.action != APPROVED_REPLACEMENT) {
            int press = wait_retry(error, main_backup_sha(choice.sha));
            if (press < 0) return stopped("Cannot prepare retry");
            if (press == PRESS_UP) {
                if (!approve_image(choice.sha, 1)) continue;
                choice.action = RESTORE_PREVIOUS;
            }
        }
        restoring = choice.action == RESTORE_PREVIOUS;
        draw_install(1);
        if (screen_show(1)) return 1;
        error = install_main(retry ? &choice : NULL, mount_card);
        if (mounted) {
            stop_worker();
            fprintf(stderr, "Install: %s\n", error ? error : "verified; booting MainOS");
            fsync(STDERR_FILENO);
            if (console < 0 || dup2(console, STDERR_FILENO) < 0) close(STDERR_FILENO);
            if (unmount_card()) return stopped("Cannot unmount SD");
            mounted = 0;
        }
        if (!error) break;
        state = install_state();
        if (state != READY && state != CHECKING && state != RUNNING) return stopped(error);
        retry = 1;
        if (choice.action == REVIEW_REPLACEMENT && approve_image(choice.sha, 0)) {
            choice.action = APPROVED_REPLACEMENT;
        } else {
            choice.action = RETRY_ORIGINAL;
        }
    }
    if (console >= 0) close(console);
    return reboot_main(restoring ? "RESTORED" : "VERIFIED");
}
