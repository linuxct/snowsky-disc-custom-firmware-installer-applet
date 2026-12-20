#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/vfs.h>
#include <unistd.h>
#include "device.h"
#include "gpio.h"
#include "session.h"

/* Linux 4.4 fs/ubifs/ubifs.h; not exported in this toolchain's linux/magic.h. */
#define UBIFS_SUPER_MAGIC 0x24051905UL

static int lock_fd = -1;
static int recovery_locked;
static sigset_t original;

static int correct_root(int recovery) {
    const char *want = recovery ? "root=/dev/mtdblock_bbt_ro4" : "root=/dev/mtdblock_bbt_ro2";
    FILE *f = fopen("/proc/cmdline", "r");
    if (!f) return 0;
    char arg[256];
    int match = 0;
    while (fscanf(f, "%255s", arg) == 1)
        if (!strncmp(arg, "root=", 5)) match = !strcmp(arg, want);
    int ok = feof(f) && !ferror(f) && match;
    fclose(f);
    return ok;
}

const char *device_lock(int in_recovery) {
    struct statfs fs;
    if (!correct_root(in_recovery)) return "Wrong running slot";
    if (statfs(STATE_DIR, &fs) || (unsigned long)fs.f_type != UBIFS_SUPER_MAGIC)
        return "Userdata not mounted";
    int fd = open("/tmp/disc-install.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return "Cannot lock installer";
    if (flock(fd, LOCK_EX | LOCK_NB)) {
        close(fd);
        return "Installation busy";
    }
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGQUIT);
    sigaddset(&block, SIGHUP);
    sigaddset(&block, SIGTERM);
    if (sigprocmask(SIG_BLOCK, &block, &original)) {
        close(fd);
        return "Signal guard failed";
    }
    lock_fd = fd;
    recovery_locked = in_recovery;
    return NULL;
}

void device_unlock(void) {
    close(lock_fd);
    lock_fd = -1;
    recovery_locked = 0;
    sigprocmask(SIG_SETMASK, &original, NULL);
}

enum { GAUGE = 0x64, CHARGER = 0x1a };

struct power_bus {
    int fd;
    struct power_pins pins;
};

static int open_power_bus(struct power_bus *bus) {
    bus->fd = open("/dev/i2c-2", O_RDWR | O_CLOEXEC);
    if (bus->fd >= 0) return 0;
    /* Don't mistake a permission error, missing devnode, or a busy driver
     * for permission to take over the pins. Never do this in MainOS. */
    if (!recovery_locked || errno != ENOENT ||
        !access("/sys/bus/i2c/devices/i2c-2", F_OK) || errno != ENOENT) return -1;
    return power_pins_open(&bus->pins);
}

/* Read-only on either transport. Require consistent software-bus samples. */
static int power_reg(const struct power_bus *bus, int address, unsigned char reg) {
    if (bus->fd < 0) {
        int value = power_pins_read(&bus->pins, address, reg);
        return value >= 0 && value == power_pins_read(&bus->pins, address, reg) ? value : -1;
    }
    if (ioctl(bus->fd, address == GAUGE ? I2C_SLAVE : I2C_SLAVE_FORCE, address)) return -1;
    union i2c_smbus_data data;
    struct i2c_smbus_ioctl_data req = {
        .read_write = I2C_SMBUS_READ, .command = reg,
        .size = I2C_SMBUS_BYTE_DATA, .data = &data
    };
    return ioctl(bus->fd, I2C_SMBUS, &req) == 0 ? data.byte : -1;
}

static int power_good(int capacity, int control, int status) {
    if (capacity > 40 && capacity <= 100) return 1;
    return control >= 0 && !(control & 0x20) && status >= 0 && (status & 4) &&
           (status >> 5) != 0 && (status >> 5) != 7;
}

/* A positively powered USB device state is independent of I2C. Don't use
 * mere attachment, OTG host mode, or a cached charger type as evidence. */
static int usb_powered(void) {
    /* The DISC DT has both otg and otg_new nodes. The UDC's sysfs name
     * comes from the bound controller, not the name in the SDK example. */
    DIR *dir = opendir("/sys/class/udc");
    if (!dir) return 0;
    struct dirent *entry;
    int powered = 0;
    while (!powered && (entry = readdir(dir))) {
        if (entry->d_name[0] == '.') continue;
        char path[sizeof entry->d_name + sizeof "/state"];
        snprintf(path, sizeof path, "%s/state", entry->d_name);
        int fd = openat(dirfd(dir), path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        char state[32];
        ssize_t n = read(fd, state, sizeof state - 1);
        close(fd);
        if (n <= 0) continue;
        state[n] = 0;
        powered = !strcmp(state, "powered\n") || !strcmp(state, "addressed\n") ||
                  !strcmp(state, "configured\n");
    }
    closedir(dir);
    return powered;
}

const char *check_power(void) {
    FILE *f = fopen("/sys/class/power_supply/cw221X-bat/capacity", "r");
    int capacity = -1, control = -1, status = -1;
    if (f) {
        char extra;
        if (fscanf(f, "%3d %c", &capacity, &extra) != 1) capacity = -1;
        fclose(f);
    }
    if (power_good(capacity, -1, -1)) return NULL;
    struct power_bus bus;
    int opened = !open_power_bus(&bus);
    int id = -1, mode = -1, state = -1;
    if (opened) {
        /* Only trust SOC from a recognized, active, ready CW221X. */
        if (capacity < 0) {
            id = power_reg(&bus, GAUGE, 0x00);
            if (id == 0xa0) mode = power_reg(&bus, GAUGE, 0x08);
            if (mode == 0) state = power_reg(&bus, GAUGE, 0xa7);
            if (state >= 0 && (state & 0x0c) == 0x0c) capacity = power_reg(&bus, GAUGE, 0x04);
        }
        if (!power_good(capacity, -1, -1)) {
            control = power_reg(&bus, CHARGER, 0x01);
            status = power_reg(&bus, CHARGER, 0x08);
        }
        if (bus.fd >= 0) close(bus.fd);
        else power_pins_close(&bus.pins);
    }
    int usb = recovery_locked && control < 0 && status < 0 &&
              !power_good(capacity, control, status) && usb_powered();
    if (recovery_locked)
        fprintf(stderr, "Power: %s gauge id=%d mode=%d state=%d capacity=%d "
                "charger control=%d status=%d USB device power=%d\n",
                !opened ? "no bus" : bus.fd >= 0 ? "i2c-2" : "GPIO",
                id, mode, state, capacity, control, status, usb);
    if (usb || power_good(capacity, control, status)) return NULL;
    return capacity < 0 || capacity > 100 ? "Cannot read battery" : "Battery 40% or less";
}
