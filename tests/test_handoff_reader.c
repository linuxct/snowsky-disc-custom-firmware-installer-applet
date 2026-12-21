/* SDCR's own single-block NAND and boot-probe model includes actions.c,
 * which in turn includes its pinned engine's session.c. No installer headers
 * or request construction on this side of the process boundary. */
#define main actions_test_main
#include <tests/test_actions.c>
#undef main

static unsigned mounts;
static const char *mount_card(void) {
    assert(recovery && install_state() == CHECKING);
    ++mounts;
    return NULL;
}

static void load_block_file(const char *path, unsigned char *buf) {
    struct image image;
    assert(!image_open(&image, path, BLOCK_SIZE_BYTES));
    assert(!image_read_block(&image, 0, buf) && !close(image.fd));
}

static void check_snapshot(void) {
    unsigned char sha[SHA_LEN];
    char hex[65], path[SNAPSHOT_PATH_SIZE];
    assert(!hash_block(sample, sizeof sample, sha));
    sha_text(sha, hex);
    snprintf(path, sizeof path, MAIN_BACKUPS "/%s.squashfs", hex);
    struct image backup;
    assert(!image_open(&backup, path, sizeof sample));
    assert(backup.size == sizeof sample && !memcmp(backup.sha, sha, SHA_LEN));
    assert(!close(backup.fd));
}

int main(int argc, char **argv) {
    assert(argc == 3 && !chdir(argv[1]));
    int plain = !strcmp(argv[2], "plain"), changed = !strcmp(argv[2], "changed");
    char flag[11];
    int fd = open("mtd5", O_RDONLY);
    assert(fd >= 0 && read(fd, flag, sizeof flag) == sizeof flag && !close(fd));
    recovery = !memcmp(flag, "ota:kernel2", sizeof flag);
    assert(recovery && install_state() == (plain ? NO_REQUEST : READY));
    load_block_file("mtd2", sample);
    memcpy(installed, sample, sizeof installed);

    static unsigned char approved[BLOCK_SIZE_BYTES];
    if (!plain) {
        load_block_file(!strcmp(argv[2], "root") ? CARD "/new.squashfs" : SOURCE, approved);
        assert(memcmp(approved, sample, sizeof sample));
    }
    if (changed) {
        assert(!rename(SOURCE, "approved"));
        assert(!rename(CARD "/new.squashfs", SOURCE));
    }

    const char *err = os_auto(mount_card);
    assert(mounts == (unsigned)!plain);
    if (plain || changed) {
        assert(err && recovery && !erases && !probes && !copies && !digests);
        assert(!memcmp(installed, sample, sizeof sample));
        assert(access(MAIN_BACKUPS, F_OK) < 0 && errno == ENOENT);
        if (changed) {
            assert(!strcmp(err, "Image changed on SD") && install_state() == CHECKING);
            /* Putting the right bytes back must not re-arm automatic install. */
            assert(!rename("approved", SOURCE));
        }
    } else {
        assert(!err && !recovery && erases == 1 && probes == 1 && copies == 1);
        assert(!memcmp(installed, approved, sizeof installed));
        check_snapshot();
    }
    assert(install_state() == (changed ? CHECKING : NO_REQUEST));
    if (!changed) assert(access(REQUEST, F_OK) < 0 && errno == ENOENT);
    assert(os_auto(mount_card) && mounts == (unsigned)!plain);
    assert(!system_slot.open && !selector.open);
    return 0;
}
