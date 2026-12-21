#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <mz.h>
#include <mz_strm.h>
#include <mz_zip.h>
#include <mz_zip_rw.h>
#include "verify.h"

/* The Ingenic sysroot does not ship headers for the DISC's libcrypto 1.1. */
typedef unsigned char byte;
typedef struct evp_pkey_st EVP_PKEY;
typedef struct evp_md_ctx_st EVP_MD_CTX;
typedef struct evp_md_st EVP_MD;
typedef struct evp_cipher_ctx_st EVP_CIPHER_CTX;
typedef struct evp_cipher_st EVP_CIPHER;
extern EVP_PKEY *PEM_read_PUBKEY(FILE *, EVP_PKEY **, int (*)(char *,int,int,void *), void *);
extern void EVP_PKEY_free(EVP_PKEY *);
extern EVP_MD_CTX *EVP_MD_CTX_new(void);
extern void EVP_MD_CTX_free(EVP_MD_CTX *);
extern const EVP_MD *EVP_sha256(void);
extern int EVP_DigestVerifyInit(EVP_MD_CTX *, void *, const EVP_MD *, void *, EVP_PKEY *);
extern int EVP_DigestVerify(EVP_MD_CTX *, const byte *, size_t, const byte *, size_t);
extern byte *SHA256(const byte *, size_t, byte *), *MD5(const byte *, size_t, byte *);
extern int PKCS5_PBKDF2_HMAC(const char *, int, const byte *, int, int, const EVP_MD *, int, byte *);
extern EVP_CIPHER_CTX *EVP_CIPHER_CTX_new(void);
extern void EVP_CIPHER_CTX_free(EVP_CIPHER_CTX *);
extern const EVP_CIPHER *EVP_aes_256_cbc(void);
extern int EVP_DecryptInit_ex(EVP_CIPHER_CTX *, const EVP_CIPHER *, void *, const byte *, const byte *);
extern int EVP_DecryptUpdate(EVP_CIPHER_CTX *, byte *, int *, const byte *, int);
extern int EVP_DecryptFinal_ex(EVP_CIPHER_CTX *, byte *, int *);

#define TRUST_ANCHOR "/etc/ota_bin/ecc_public.pem"
#define HEX "0123456789abcdef"
enum { MAX_FILES = 256, PATH_SIZE = 160, MAX_CHUNK = 1024*1024+32 };
/* No extraction: keep only a single encrypted chunk and the expected hashes. */
static byte buf[MAX_CHUNK + 1];
static struct entry {
    char path[PATH_SIZE], md5[33], sha[65];
    int seen;
} files[MAX_FILES];
static int count;

static struct entry *lookup(const char *path) {
    for (int i = 0; i < count; ++i)
        if (!strcmp(files[i].path, path)) return files + i;
    return NULL;
}

static struct entry *add(const char *path) {
    if (count == MAX_FILES || strlen(path) >= PATH_SIZE || lookup(path)) return NULL;
    struct entry *e = files + count++;
    *e = (struct entry){0};
    strcpy(e->path, path);
    return e;
}

static int read_entry(void *zip, byte *out, int limit) {
    mz_zip_file *info;
    if (mz_zip_reader_entry_get_info(zip, &info) || info->uncompressed_size < 0 ||
        info->uncompressed_size > limit || mz_zip_reader_entry_open(zip)) return -1;
    int size = (int)info->uncompressed_size, pos = 0;
    while (pos < size) {
        int n = mz_zip_reader_entry_read(zip, out + pos, size - pos);
        if (n <= 0) break;
        pos += n;
    }
    if (mz_zip_reader_entry_close(zip) || pos != size) return -1;
    out[size] = 0;
    return size;
}

static int text(void *zip, const char *path, int limit) {
    if (mz_zip_reader_locate_entry(zip, path, 0)) return -1;
    int n = read_entry(zip, buf, limit);
    return n > 0 && !memchr(buf, 0, n) ? n : -1;
}

static int matches(const byte *digest, int n, const char *hex) {
    static const char digits[] = HEX;
    for (int i = 0; i < n; ++i)
        if (digits[digest[i] >> 4] != hex[2*i] || digits[digest[i] & 15] != hex[2*i+1]) return 0;
    return 1;
}

/* The outer config isn't signed. Bind it to each authenticated inner version. */
static int version_matches(int size, int version) {
    if (size < 32 || size > 4096 || memcmp(buf, "Salted__", 8)) return 0;
    byte key_iv[48], clear[4096 + 16];
    int n, tail;
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    int ok = ctx && PKCS5_PBKDF2_HMAC("fo123", 5, buf+8, 8, 10000, EVP_sha256(), 48, key_iv) == 1 &&
        EVP_DecryptInit_ex(ctx, EVP_aes_256_cbc(), NULL, key_iv, key_iv+32) == 1 &&
        EVP_DecryptUpdate(ctx, clear, &n, buf+16, size-16) == 1 &&
        EVP_DecryptFinal_ex(ctx, clear+n, &tail) == 1;
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) return 0;
    clear[n+tail] = 0;
    char prefix[40];
    snprintf(prefix, sizeof prefix, "ota_version=%d\n", version);
    return !strncmp((char *)clear, prefix, strlen(prefix));
}

static const char *component(void *zip, EVP_PKEY *key, const char *name, int version) {
    char dir[48], path[PATH_SIZE];
    snprintf(dir, sizeof dir, "%s/ota_v%d/", name, version);
    snprintf(path, sizeof path, "%smanifest.sha256.sig", dir);
    if (!add(path) || mz_zip_reader_locate_entry(zip, path, 0)) return "Missing signature";
    byte sig[129];
    int size = read_entry(zip, sig, 128);
    snprintf(path, sizeof path, "%smanifest.sha256", dir);
    int len = text(zip, path, 65536);
    if (size < 1 || len < 1 || !add(path)) return "Missing manifest";
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    int ok = ctx && EVP_DigestVerifyInit(ctx, NULL, EVP_sha256(), NULL, key) == 1 &&
        EVP_DigestVerify(ctx, sig, size, buf, len) == 1;
    EVP_MD_CTX_free(ctx);
    if (!ok) return !strcmp(name, "main_os") ? "Bad OS signature" : "Bad recovery signature";

    char *save, *line = strtok_r((char *)buf, "\n", &save);
    int kernel = 0, rootfs = 0;
    for (; line; line = strtok_r(NULL, "\n", &save)) {
        char *end = strstr(line, ")= ");
        if (strncmp(line, "SHA256(ota/", 11) || !end || end <= line+11 ||
            strlen(end+3) != 64 || strspn(end+3, HEX) != 64) return "Bad manifest";
        *end = 0;
        const char *file = line+11;
        if (!strcmp(file, "manifest.sha256")) continue; /* vendor self-entry */
        if (strchr(file, '/') || !strstr(file, ".enc") ||
            snprintf(path, sizeof path, "%s%s", dir, file) >= (int)sizeof path) return "Bad payload name";
        struct entry *e = add(path);
        if (!e) return "Duplicate or excess file";
        strcpy(e->sha, end+3);
        kernel |= !strncmp(file, "xImage.0000.", 12);
        rootfs |= !strncmp(file, "rootfs.squashfs.0000.", 21);
    }
    snprintf(path, sizeof path, "%sota_update.in.enc", dir);
    struct entry *config = lookup(path);
    byte hash[32];
    if (!kernel || !rootfs || !config || mz_zip_reader_locate_entry(zip, path, 0)) return "Missing image metadata";
    int n = read_entry(zip, buf, 4096);
    if (n <= 0 || !matches(SHA256(buf, n, hash), 32, config->sha) || !version_matches(n, version))
        return "Wrong inner version";
    snprintf(path, sizeof path, "%sota_v%d.ok", dir, version);
    return add(path) ? NULL : "Invalid marker";
}

static int md5_table(void *zip) {
    if (text(zip, "md5_file_info.txt", 65536) < 0) return 0;
    char *save, *line = strtok_r((char *)buf, "\n", &save);
    int rows = 0;
    for (; line; line = strtok_r(NULL, "\n", &save)) {
        if (strspn(line, HEX) != 32 || strncmp(line+32, "  ", 2)) return 0;
        struct entry *e = lookup(line+34);
        if (!e || *e->md5) return 0;
        memcpy(e->md5, line, 32);
        ++rows;
    }
    return rows == count && add("md5_file_info.txt");
}

static const char *contents(void *zip, const struct versions *v) {
    char os_dir[40], rec[40];
    snprintf(os_dir, sizeof os_dir, "main_os/ota_v%d/", v->main_os);
    snprintf(rec, sizeof rec, "recovery/ota_v%d/", v->recovery);
    int rc = mz_zip_reader_goto_first_entry(zip), entries = 0, found = 0;
    for (; rc == MZ_OK; rc = mz_zip_reader_goto_next_entry(zip)) {
        mz_zip_file *info;
        if (++entries > MAX_FILES+4 || mz_zip_reader_entry_get_info(zip, &info) ||
            !info->filename || strlen(info->filename) != info->filename_size ||
            (info->flag & MZ_ZIP_FLAG_ENCRYPTED) || (info->linkname && *info->linkname) ||
            S_ISLNK(info->external_fa >> 16)) return "Unsafe ZIP entry";
        const char *path = info->filename;
        if (!info->uncompressed_size && (!strcmp(path, "main_os/") || !strcmp(path, os_dir) ||
            !strcmp(path, "recovery/") || !strcmp(path, rec))) continue;
        struct entry *e = lookup(path);
        if (!e || e->seen) return "Unexpected ZIP entry";
        e->seen = 1;
        ++found;
        int n = read_entry(zip, buf, MAX_CHUNK);
        if (n < 0) return "Bad ZIP or chunk size";
        byte hash[32];
        if (*e->sha && !matches(SHA256(buf, n, hash), 32, e->sha)) return "Payload hash mismatch";
        if (*e->md5 && !matches(MD5(buf, n, hash), 16, e->md5)) return "Storage MD5 mismatch";
    }
    return rc == MZ_END_OF_LIST && found == count ? NULL : "Incomplete ZIP";
}

static const char *check(void *zip, EVP_PKEY *key, struct versions *target) {
    count = 0;
    int n = text(zip, "ota_config.in", 128);
    if (n < 0 || sscanf((char *)buf, "current_version=%6d\nrecovery_version=%6d", &target->main_os,
                       &target->recovery) != 2 || target->main_os <= 0 || target->recovery <= 0)
        return "Not a DISC OTA";
    char expected[128];
    snprintf(expected, sizeof expected, "current_version=%d\nrecovery_version=%d\n", target->main_os, target->recovery);
    if (strcmp((char *)buf, expected)) return "Invalid OTA config";
    add("ota_config.in");
    const char *reason = component(zip, key, "main_os", target->main_os);
    if (!reason) reason = component(zip, key, "recovery", target->recovery);
    if (!reason && !md5_table(zip)) reason = "Bad storage index";
    return reason ? reason : contents(zip, target);
}

const char *verify_ota(const char *path, struct versions *target) {
    FILE *f = fopen(TRUST_ANCHOR, "r");
    if (!f) return "No system trust key";
    EVP_PKEY *key = PEM_read_PUBKEY(f, NULL, NULL, NULL);
    fclose(f);
    if (!key) return "Invalid system key";
    void *zip = NULL;
    const char *reason = "Not an OTA ZIP";
    if (mz_zip_reader_create(&zip)) {
        if (mz_zip_reader_open_file(zip, path) == MZ_OK) {
            reason = check(zip, key, target);
            mz_zip_reader_close(zip);
        }
        mz_zip_reader_delete(&zip);
    }
    EVP_PKEY_free(key);
    return reason;
}
