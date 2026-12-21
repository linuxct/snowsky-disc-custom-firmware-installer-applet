/* Exercise the private path checks in an isolated fixture directory without
 * requiring chroot, a loop device, mount privileges or any NAND hardware. */
#include "../src/squash.c"
#include <assert.h>
#include <limits.h>

static struct image img;
static unsigned char block[BLOCK_SIZE_BYTES];
static const unsigned char abc[] =
    "\xba\x78\x16\xbf\x8f\x01\xcf\xea\x41\x41\x40\xde\x5d\xae\x22\x23"
    "\xb0\x03\x61\xa3\x96\x17\x7a\x9c\xb4\x10\xff\x61\xf2\x00\x15\xad";

static void test_hash(void) {
    unsigned char sha[SHA_LEN];
    hash_ctx *ctx = hash_begin();
    assert(ctx && !hash_update(ctx, "a", 1) && !hash_update(ctx, "bc", 2));
    assert(!hash_end(ctx, sha));
    assert(!memcmp(sha, abc, SHA_LEN));
}

static void test_input(int fd) {
    assert(image_open(&img, "image", UINT64_MAX)); /* empty */
    assert(image_open(&img, ".", UINT64_MAX));
    assert(!mkfifo("fifo", 0600));
    assert(image_open(&img, "fifo", UINT64_MAX));
    assert(!unlink("fifo"));
    assert(pwrite(fd, "abc", 3, 0) == 3);
    assert(!symlink("image", "link"));
    assert(image_open(&img, "link", UINT64_MAX));
    assert(!unlink("link"));
    assert(image_open(&img, "image", 2));
    assert(!image_open(&img, "image", 3));
    assert(img.size == 3 && !memcmp(img.sha, abc, SHA_LEN));
    assert(image_check_header(&img));
    assert(!close(img.fd));
    assert(!ftruncate(fd, (off_t)MAX_BLOCKS * BLOCK_SIZE_BYTES + 1));
    assert(image_open(&img, "image", UINT64_MAX));
    assert(!ftruncate(fd, ((off_t)1 << 32) + 3)); /* never wrap to 3 bytes */
    assert(image_open(&img, "image", UINT64_MAX));
}

static void test_blocks(int fd) {
    static unsigned char data[BLOCK_SIZE_BYTES + 3];
    memset(data, 0x5a, BLOCK_SIZE_BYTES);
    memcpy(data + BLOCK_SIZE_BYTES, "abc", 3);
    assert(!ftruncate(fd, 0));
    assert(pwrite(fd, data, sizeof data, 0) == (ssize_t)sizeof data);
    assert(!image_open(&img, "image", sizeof data));
    unsigned char sha[SHA_LEN];
    assert(SHA256(data, sizeof data, sha) && !memcmp(img.sha, sha, SHA_LEN));
    assert(!memcmp(img.blocks[1], abc, SHA_LEN));
    assert(!rename("image", "pinned"));
    assert(!image_read_block(&img, 0, block));
    assert(!memcmp(block, data, BLOCK_SIZE_BYTES));
    assert(!image_read_block(&img, 1, block));
    assert(!memcmp(block, "abc", 3));
    for (size_t i = 3; i < sizeof block; ++i) assert(block[i] == 0xff);
    assert(image_read_block(&img, 2, block));
    assert(image_read_block(&img, UINT_MAX, block));

    /* Mutate only the middle of the first block without changing file size. */
    assert(pwrite(fd, "!", 1, BLOCK_SIZE_BYTES / 2) == 1);
    assert(image_read_block(&img, 0, block));
    assert(!image_read_block(&img, 1, block));
    assert(!ftruncate(fd, sizeof data + 1));
    assert(image_read_block(&img, 1, block));
    assert(!ftruncate(fd, sizeof data - 1));
    assert(image_read_block(&img, 1, block));
    assert(!close(img.fd));
    assert(!rename("pinned", "image"));
}

static void test_backup(int fd) {
    const off_t full = 25 * 1024 * 1024;
    assert(!ftruncate(fd, 3));
    assert(pwrite(fd, "abc", 3, 0) == 3);
    assert(!image_open_backup(&img, "image", 3));
    assert(!memcmp(img.sha, abc, SHA_LEN));
    assert(!close(img.fd));
    assert(image_open_backup(&img, "image", 4));
    assert(!ftruncate(fd, full - 1));
    assert(image_open_backup(&img, "image", 3));
    assert(!ftruncate(fd, full - BLOCK_SIZE_BYTES));
    assert(image_open_backup(&img, "image", full - BLOCK_SIZE_BYTES + 1));
    assert(!image_open_backup(&img, "image", 3));
    assert(img.size == 3 && !memcmp(img.sha, abc, SHA_LEN));
    assert(!image_read_block(&img, 0, block) && block[3] == 0xff);
    assert(!close(img.fd));
    assert(!ftruncate(fd, full));
    assert(image_open_backup(&img, "image", 0));
    assert(image_open_backup(&img, "image", full + 1));
    assert(!image_open_backup(&img, "image", 3));
    assert(img.size == 3 && !memcmp(img.sha, abc, SHA_LEN));
    assert(!image_read_block(&img, 0, block));
    assert(!memcmp(block, "abc", 3) && block[3] == 0xff);
    assert(image_read_block(&img, 1, block));
    assert(!ftruncate(fd, full + 1));
    assert(image_read_block(&img, 0, block));
    assert(!close(img.fd));
    assert(image_open_backup(&img, "image", 3));
}

static void test_header(int fd) {
    unsigned char sb[128] = {
        'h', 's', 'q', 's', [14] = 2, [20] = 3, [22] = 17, [28] = 4, [40] = 120
    };
    const unsigned char bad[][2] = {
        {0, 'x'}, {28, 3}, {30, 1}, /* magic, major, minor */
        {20, 1}, {21, 1},          /* compression */
        {12, 1}, {22, 16}, {22, 49}, /* non-power of two, log mismatch, large shift */
        {40, 95}, {40, 129}, {47, 1} /* bytes_used below/above bounds or high bits */
    };
    assert(!ftruncate(fd, sizeof sb));
    assert(pwrite(fd, sb, sizeof sb, 0) == (ssize_t)sizeof sb);
    assert(!image_open(&img, "image", sizeof sb));
    assert(!image_check_header(&img));
    uint32_t span;
    assert(!image_main_span(sb, BLOCK_SIZE_BYTES, &span) && span == BLOCK_SIZE_BYTES);
    assert(image_main_span(sb, 119, &span));
    assert(pwrite(fd, "x", 1, 100) == 1); /* still well formed, no longer pinned */
    assert(image_check_header(&img));
    assert(!close(img.fd));
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        unsigned offset = bad[i][0];
        unsigned char old = sb[offset];
        sb[offset] = bad[i][1];
        assert(pwrite(fd, sb, sizeof sb, 0) == (ssize_t)sizeof sb);
        assert(!image_open(&img, "image", sizeof sb));
        assert(image_check_header(&img));
        assert(!close(img.fd));
        sb[offset] = old;
    }
}

static void put_file(const char *path, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, mode);
    assert(fd >= 0 && write(fd, "x", 1) == 1 && !close(fd));
}

static void test_boot_files(void) {
    const char *dirs[] = {"bin", "sbin", "etc", "etc/init.d", "usr", "usr/bin"};
    size_t count = sizeof dirs / sizeof dirs[0];
    for (size_t i = 0; i < count; ++i) assert(!mkdir(dirs[i], 0700));
    assert(!symlink("bin/busybox", "linuxrc"));
    assert(!symlink("../bin/busybox", "sbin/init"));
    put_file("etc/inittab", 0644);
    assert(check_boot_files(0)); /* dangling BusyBox links */
    put_file("bin/busybox", 0755);
    assert(!check_boot_files(0));
    assert(check_boot_files(1));
    assert(!unlink("sbin/init"));
    put_file("sbin/init", 0644);
    assert(check_boot_files(0));
    assert(!chmod("sbin/init", 0755));
    assert(!check_boot_files(0));
    put_file("usr/bin/recovery-ui", 0755);
    put_file("usr/bin/recovery", 0755);
    put_file("etc/init.d/S98FIIO_recovery", 0755);
    assert(check_boot_files(1));
    put_file("etc/fiio-recovery-stock", 0755);
    assert(!check_boot_files(1) && check_boot_files(0));
    const char *extra[] = {"usr/bin/recovery-ui", "usr/bin/recovery", "etc/init.d/S98FIIO_recovery", "etc/fiio-recovery-stock"};
    for (size_t i = 0; i < sizeof extra / sizeof extra[0]; ++i) {
        assert(!chmod(extra[i], 0644));
        assert(check_boot_files(1));
        assert(!chmod(extra[i], 0755));
    }
    assert(!unlink("etc/inittab") && !mkdir("etc/inittab", 0700));
    assert(check_boot_files(0) && check_boot_files(1));
    assert(!rmdir("etc/inittab"));
    for (size_t i = 0; i < sizeof extra / sizeof extra[0]; ++i) assert(!unlink(extra[i]));
    assert(!unlink("linuxrc") && !unlink("sbin/init") && !unlink("bin/busybox"));
    while (count) assert(!rmdir(dirs[--count]));
}

int main(void) {
    char dir[] = "/tmp/disc-test-image-XXXXXX";
    umask(0077);
    assert(mkdtemp(dir) && !chdir(dir));
    int fd = open("image", O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0);
    test_hash();
    test_input(fd);
    test_blocks(fd);
    test_backup(fd);
    test_header(fd);
    assert(!close(fd) && !unlink("image"));
    test_boot_files();
    assert(!chdir("/") && !rmdir(dir));
    puts("Image tests passed");
    return 0;
}
