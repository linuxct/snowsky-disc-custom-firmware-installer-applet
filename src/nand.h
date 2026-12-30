#ifndef DISC_NAND_H
#define DISC_NAND_H

#include <stdio.h>
#include "image.h"
struct nand;
enum partition {
    PART_MAIN, PART_RECOVERY, PART_OTA,
#ifdef SDCR_BUILD
    PART_RECOVERY_KERNEL,
#endif
};

/* The running MainOS may only probe its own capacity. Actual filesystem
 * operations require the exclusive boot view held from open to close. */
const char *nand_preflight_main(uint64_t size);
/* The caller owns the optional diagnostic stream through nand_close. */
const char *nand_open(struct nand **out, enum partition part, FILE *log);
#ifdef SDCR_BUILD
const char *nand_open_readonly(struct nand **out, enum partition part, FILE *log);
const char *nand_require_main(struct nand *ota);
/* Borrowed physical snapshot, valid until the next NAND operation. */
const char *nand_read_spl(unsigned char **bytes, FILE *log);
#endif
void nand_close(struct nand *n);
const char *nand_fits(struct nand *n, uint64_t size);

/* Handles may coexist; serialize operations (shared block buffers).
 * The digest and the copy both require agreement between raw and boot views.
 * Supply an empty file for backup; the caller owns its sync and publication. */
const char *nand_main_size(struct nand *n, uint32_t *size);
const char *nand_backup_digest(struct nand *n, uint64_t size, unsigned char digest[SHA_LEN]);
const char *nand_backup(struct nand *n, int out_fd, uint64_t size);
/* MainOS requires a durable checkpoint immediately before the first erase
 * attempt. A comparison-only pass never invokes it. */
const char *nand_flash(struct nand *n, const struct image *img,
                       const char *(*before_erase)(void *), void *context);
const char *nand_flag(struct nand *n, int recovery);

#endif
