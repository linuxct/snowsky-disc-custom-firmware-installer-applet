#define _GNU_SOURCE
#include <dirent.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "power_lines.h"

static int adapter, claim_error, claimed, attempts, bus_error = ENOENT;
static const char *usb, *sysfs;

enum { CLAIM = 10, RELEASE, CLK_DIR, DATA_DIR, CLK_VALUE, DATA_VALUE };
static int board_open(const char *path, int flags, ...) {
    (void)flags;
    if (!strcmp(path, "/dev/i2c-2")) { errno = bus_error; return -1; }
    if (!strcmp(path, "/sys/class/gpio/export")) return CLAIM;
    if (!strcmp(path, "/sys/class/gpio/unexport")) return RELEASE;
    if (!strcmp(path, "/sys/class/gpio/gpio54/direction")) return CLK_DIR;
    if (!strcmp(path, "/sys/class/gpio/gpio55/direction")) return DATA_DIR;
    if (!strcmp(path, "/sys/class/gpio/gpio54/value")) return CLK_VALUE;
    if (!strcmp(path, "/sys/class/gpio/gpio55/value")) return DATA_VALUE;
    abort();
}

static int board_access(const char *path, int mode) {
    assert(!strcmp(path, "/sys/bus/i2c/devices/i2c-2") && mode == F_OK);
    if (adapter) return 0;
    errno = ENOENT;
    return -1;
}

static FILE *board_file(const char *path, const char *mode) {
    assert(!strcmp(path, "/sys/class/power_supply/cw221X-bat/capacity"));
    return sysfs ? fmemopen((void *)sysfs, strlen(sysfs), mode) : NULL;
}

static DIR *board_dir(const char *path) {
    assert(!strcmp(path, "/sys/class/udc"));
    if (!usb) return NULL;
    FILE *f = fopen("13500000.otg_new/state", "w");
    assert(f && fputs(usb, f) >= 0 && !fclose(f));
    return opendir(".");
}

static ssize_t board_write(int fd, const void *buf, size_t n) {
    assert(n == 2);
    int pin = !memcmp(buf, "54", 2) ? 1 : !memcmp(buf, "55", 2) ? 2 : 0;
    assert(pin);
    if (fd == CLAIM) {
        ++attempts;
        if (pin == claim_error) return -1;
        assert(!(claimed & pin));
        claimed |= pin;
    } else {
        assert(fd == RELEASE && (claimed & pin));
        claimed &= ~pin;
    }
    return n;
}

static ssize_t board_pwrite(int fd, const void *buf, size_t n, off_t off) {
    assert(off == 0 && (fd == CLK_DIR || fd == DATA_DIR));
    assert(claimed & (fd == CLK_DIR ? 1 : 2));
    line_change(fd == CLK_DIR, buf, n);
    return n;
}

static ssize_t board_pread(int fd, void *buf, size_t n, off_t off) {
    assert(off == 0 && n == 1 && (fd == CLK_VALUE || fd == DATA_VALUE));
    *(char *)buf = line_value(fd == CLK_VALUE);
    return 1;
}

#define open board_open
#define close(fd) do { if ((fd) < CLAIM) close(fd); } while (0)
#define opendir board_dir
#define access board_access
#define fopen board_file
#define write board_write
#define pwrite board_pwrite
#define pread board_pread
#include "../src/gpio.c"
#include "../src/device.c"
#undef close
#undef opendir

static void expect(const char *error) {
    const char *result = check_power();
    assert(error ? result && !strcmp(result, error) : !result);
    assert(!claimed && !active && clock_high && data_high);
}

int main(void) {
    char dir[] = "/tmp/disc-power-XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir) && !mkdir("13500000.otg_new", 0700));
    const char *unknown = "Cannot read battery", *low = "Battery 40% or less";
    expect(unknown); /* No recovery lock. */
    recovery_locked = 1;
    adapter = 1;
    expect(unknown);
    adapter = 0;
    bus_error = EACCES;
    expect(unknown);
    bus_error = ENOENT;
    sysfs = "75\n";
    expect(NULL);
    assert(!attempts);
    sysfs = NULL;
    expect(NULL); /* v18: 78%, no sysfs gauge, no adapter, no USB. */
    percent = 41;
    expect(NULL);
    percent = 40;
    expect(low);
    charger = 0x24;
    expect(NULL);
    boost = 1;
    usb = "configured\n";
    expect(low); /* A readable charger in boost mode vetoes USB. */
    boost = 0;
    charger = 0;
    percent = 255;
    expect(unknown);
    percent = 77;
    unstable = 1;
    expect(unknown);
    unstable = 0;
    sysfs = "4\n";
    expect(low); /* Never replace a measured low reading with raw SOC. */
    sysfs = usb = NULL;
    absent = 1;
    expect(unknown);
    absent = 0;
    stuck = 1;
    expect(unknown);
    stuck = 0;
    claim_error = 2;
    expect(unknown);
    usb = "not attached\n";
    expect(unknown);
    usb = "suspended\n";
    expect(unknown);
    usb = "configured\n";
    expect(NULL);
    usb = "powered\n";
    expect(NULL);
    usb = "addressed\n";
    expect(NULL);
    usb = "attached\n";
    expect(unknown);
    usb = NULL;
    expect(unknown);
    claim_error = 0;
    expect(NULL);
    assert(!unlink("13500000.otg_new/state") && !rmdir("13500000.otg_new"));
    assert(!chdir("/") && !rmdir(dir));
    puts("Recovery power and GPIO bus tests passed");
    return 0;
}
