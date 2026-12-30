#ifndef DISC_SESSION_H
#define DISC_SESSION_H

#include <stdio.h>
#include "image.h"

#ifndef CARD
#define CARD "/tmp/sdcard"
#endif
#ifndef STATE_DIR
#define STATE_DIR "/usr/data"
#endif
#define APP_FOLDER "disc-custom-firmware-installer"
#define REQUEST_PATH_BYTES 160
#define RECOVERY_IMG "recovery-rootfs.squashfs"
#define RETRY_IMG "RETRY.SQUASHFS"
#define BACKUP CARD "/recovery-backup.mtd" /* Read-only legacy location. */
#define MAIN_MAX (120ULL * 1024 * 1024)
#define RECOV_MAX (24ULL * 1024 * 1024)
#ifdef SDCR_BUILD
#include "recovery-id.h"
#define RECOVERY_KERNEL_IMG "recovery-kernel.bin"
#else
#define STOCK_SIZE 16527360u
#define STOCK_SHA "73b0f8e834d36c0fae9b23f8832df59195bd0f4252a42a1afe4dd15ce0898780"
#endif

/* The request lives on persistent userdata, not the removable source medium.
 * Only READY is automatic. Keep RUNNING=2: older recovery builds used it
 * both before and after the first erase, so it is never safe to cancel. */
enum install_state { NO_REQUEST, READY, RUNNING, INVALID_REQUEST, CHECKING };

FILE *installer_log(void);
const char *open_main_image(struct image *img, const char *path);
int is_zip(const char *path);
const char *prepare_install(const char *source, const struct image *payload,
                            const struct image *recovery);
const char *reinstall_recovery(const struct image *recovery);
const char *restore_recovery(void);
int stock_backup_available(void);
#ifdef SDCR_BUILD
/* Both authenticate installed Recovery against the app's pinned package.
 * Only boot_sdcr changes the selector. The caller handles reboot on success. */
const char *check_sdcr(void);
const char *boot_sdcr(void);
/* Provide BACKUP_PATH bytes for the verified SD-relative filename. */
const char *export_spl(char *relative);
#endif
enum install_state install_state(void);
const char *cancel_install(void);
/* Only available for a pending post-erase install with a pinned snapshot. */
int main_backup_sha(unsigned char sha[SHA_LEN]);
/* NULL on initial install. A replacement approval is volatile and good
 * only for the digest displayed on the immediately preceding attempt. */
struct retry_image {
    enum { RETRY_ORIGINAL, REVIEW_REPLACEMENT, APPROVED_REPLACEMENT, RESTORE_PREVIOUS } action;
    unsigned char sha[SHA_LEN];
};
const char *install_main(struct retry_image *retry, const char *(*mount_card)(void));

#endif
