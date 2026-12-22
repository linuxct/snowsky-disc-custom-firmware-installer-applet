/* Use the applet's real session and NAND code with the existing board model.
 * Nothing from this executable is linked into the recovery-side test. */
#define main nand_test_main
#include "test_nand.c"
#undef main

#define NAME "new.squashfs"

static void save(const char *path, const void *buf, size_t size) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && write(fd, buf, size) == (ssize_t)size && !close(fd));
}

int main(int argc, char **argv) {
    assert(argc == 5);
    struct image original, recovery;
    assert(!image_open(&original, argv[3], B) && !image_open(&recovery, argv[4], B));
    assert(!chdir(argv[1]) && !mkdir(CARD, 0700) && !mkdir(STATE_DIR, 0700));
    assert(!mkdir(CARD "/" APP_FOLDER, 0700));

    /* Vary only the SquashFS creation time. Both locations contain valid,
     * same-length images with the same basename, distinct from old MainOS. */
    assert(!image_read_block(&original, 0, input) && !close(original.fd));
    save("mtd2", input, B);
    input[8] ^= 1;
    save(CARD "/" NAME, input, original.size);
    input[8] ^= 3;
    save(CARD "/" APP_FOLDER "/" NAME, input, original.size);
    /* The applet passes ./name from its working directory. Expose that
     * very inode here without changing the model's relative CARD path. */
    assert(!link(CARD "/" APP_FOLDER "/" NAME, NAME));

    reset();
    int plain = !strcmp(argv[2], "plain");
    factory_flag();
    if (!plain && strcmp(argv[2], "root")) memcpy(ota.data[0], "ota:kernel", 10);
    assert(install_state() == NO_REQUEST);

    /* Pin the simulated stock Recovery so replacement must save it. */
    assert(!image_read_block(&recovery, 0, input));
    memcpy(root.data[0], input, B);
    root.data[0][8] ^= 1;
    unsigned char sha[SHA_LEN];
    assert(!hash_block(root.data, STOCK_SIZE, sha));
    sha_text(sha, expected);
    package_fixture(&recovery);

    if (plain) {
        assert(!reinstall_recovery(&recovery));
        assert(!ota.erases[0] && install_state() == NO_REQUEST);
        assert(!check_sdcr());
        assert(!ota.writable && !ota.programs[0] && !memcmp(ota.data[0], "ota:backup ", 11));
        assert(!boot_sdcr());
    } else {
        const char *path = !strcmp(argv[2], "root") ? CARD "/" NAME : "./" NAME;
        struct image selected;
        assert(!open_main_image(&selected, path));
        assert(!prepare_install(path, &selected, &recovery));
        assert(!close(selected.fd));
    }
    assert(!close(recovery.fd));
    verify_stock_copy();
    assert(root.programs[0] == 1 && !memcmp(root.data[0], input, B));
    assert(kernel.programs[0] == 1 && kernel.data[2][16] == CUSTOM_BYTE);
    assert(install_state() == (plain ? NO_REQUEST : READY));
    assert(ota.programs[0] == 1 && !memcmp(ota.data[0], "ota:kernel2", 11));
    save("mtd5", ota.data[0], PAGE_BYTES);
    return 0;
}
