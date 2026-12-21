#ifndef DISC_IMAGE_H
#define DISC_IMAGE_H

#include <stddef.h>
#include <stdint.h>

#define BLOCK_SIZE_BYTES 131072u
#define MAX_BLOCKS 1024u
#define SHA_LEN 32

struct image {
    int fd;
    uint64_t size;
    unsigned char sha[SHA_LEN];
    unsigned char blocks[MAX_BLOCKS][SHA_LEN];
    uint64_t file_size; /* May exceed size only for a legacy partition dump. */
};

typedef struct evp_md_ctx_st hash_ctx;
void sha_text(const unsigned char digest[SHA_LEN], char out[65]);
int hash_block(const void *buf, size_t n, unsigned char digest[SHA_LEN]);
hash_ctx *hash_begin(void);
int hash_update(hash_ctx *ctx, const void *buf, size_t n);
/* Always consumes ctx. Pass NULL for out to abort. */
int hash_end(hash_ctx *ctx, unsigned char out[SHA_LEN]);

/* NULL means success. On success the caller owns out->fd. Raw backups are
 * allowed: only boot candidates require the separate filesystem checks. */
const char *image_open(struct image *out, const char *path, uint64_t max_size);
/* Hash only the stock prefix. The caller must compare the known stock SHA. */
const char *image_open_backup(struct image *out, const char *path, uint64_t exact_size);
/* Check the exact source bytes against blocks[i], then pad to BLOCK_SIZE_BYTES
 * with erased NAND (0xff). Neither the block nor whole-file SHA includes padding. */
const char *image_read_block(const struct image *img, unsigned i, unsigned char *buf);
/* Validate the installed superblock and include the entire final eraseblock. */
const char *image_main_span(const unsigned char *block, uint32_t capacity, uint32_t *span);
const char *image_check_header(const struct image *img);
const char *image_check_boot(const struct image *img, int recovery);
/* Recovery has no loop driver. A new rescue image must boot-probe through
 * the verified NAND view before choosing MainOS. */
const char *image_check_written_main(void);

#endif
