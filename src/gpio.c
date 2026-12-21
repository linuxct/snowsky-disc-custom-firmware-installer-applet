#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "gpio.h"

#define GPIO "/sys/class/gpio/"

int gpio_write(const char *path, const char *value) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t len = strlen(value);
    int ok = write(fd, value, len) == (ssize_t)len;
    close(fd);
    return ok ? 0 : -1;
}

/* The DISC v18 DT routes I2C2 to PB22/PB23 (X2000 SCK/SDA), but the
 * recovery kernel lacks the controller driver. Never drive either pin high:
 * input releases the wire to its pull-up. Only touch pins we can claim. */
#define SCL "54"
#define SDA "55"

static int drive(struct power_pin pin, int release) {
    int n = release ? 2 : 3;
    return pwrite(pin.direction, release ? "in" : "low", n, 0) == n ? 0 : -1;
}

static int sample(struct power_pin pin) {
    char c;
    if (pread(pin.value, &c, 1, 0) != 1 || (c != '0' && c != '1')) return -1;
    return c - '0';
}

static void release_pin(struct power_pin pin, const char *number) {
    if (pin.direction >= 0) {
        drive(pin, 1);
        close(pin.direction);
    }
    if (pin.value >= 0) close(pin.value);
    gpio_write(GPIO "unexport", number);
}

static int claim_pin(struct power_pin *pin, const char *number) {
    if (gpio_write(GPIO "export", number)) return -1;
    char path[64];
    snprintf(path, sizeof path, GPIO "gpio%s/direction", number);
    pin->direction = open(path, O_WRONLY | O_CLOEXEC);
    snprintf(path, sizeof path, GPIO "gpio%s/value", number);
    pin->value = open(path, O_RDONLY | O_CLOEXEC);
    if (pin->direction >= 0 && pin->value >= 0 && !drive(*pin, 1)) return 0;
    release_pin(*pin, number);
    return -1;
}

void power_pins_close(struct power_pins *p) {
    release_pin(p->sda, SDA);
    release_pin(p->scl, SCL);
}

int power_pins_open(struct power_pins *p) {
    if (claim_pin(&p->scl, SCL)) return -1;
    if (claim_pin(&p->sda, SDA)) {
        release_pin(p->scl, SCL);
        return -1;
    }
    if (sample(p->scl) == 1 && sample(p->sda) == 1) return 0;
    power_pins_close(p);
    return -1;
}

/* Standard-mode I2C: at least 5 us per half-cycle. Don't depend on the
 * recovery kernel's sleep granularity or wait forever for a stuck clock. */
static unsigned micros(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned)t.tv_sec * 1000000u + t.tv_nsec / 1000;
}

static void half_cycle(void) {
    unsigned start = micros();
    while (micros() - start < 6) {}
}

static int raise_clock(struct power_pin scl) {
    half_cycle();
    if (drive(scl, 1)) return -1;
    unsigned start = micros();
    int level;
    while (!(level = sample(scl)) && micros() - start < 2000) {}
    if (level != 1) return -1;
    half_cycle();
    return 0;
}

static int start(const struct power_pins *p) {
    if (drive(p->sda, 1) || raise_clock(p->scl) || sample(p->sda) != 1 ||
        drive(p->sda, 0)) return -1;
    half_cycle();
    return drive(p->scl, 0);
}

static int bit(const struct power_pins *p, int release) {
    if (drive(p->sda, release) || raise_clock(p->scl)) return -1;
    int value = sample(p->sda);
    return drive(p->scl, 0) ? -1 : value;
}

static int send_byte(const struct power_pins *p, unsigned value) {
    for (unsigned mask = 0x80; mask; mask >>= 1) {
        int high = !!(value & mask);
        if (bit(p, high) != high) return -1;
    }
    return bit(p, 1); /* ACK is low. */
}

int power_pins_read(const struct power_pins *p, unsigned address, unsigned reg) {
    /* Register index, repeated START, one byte, NACK, STOP. No data writes. */
    if (sample(p->scl) != 1 || sample(p->sda) != 1) return -1;
    int value = -1;
    if (start(p) || send_byte(p, address << 1) || send_byte(p, reg) ||
        start(p) || send_byte(p, (address << 1) | 1)) goto stop;
    int byte = 0;
    for (int i = 0; i < 8; ++i) {
        int b = bit(p, 1);
        if (b < 0) goto stop;
        byte = (byte << 1) | b;
    }
    if (bit(p, 1) == 1) value = byte;
stop:
    if (drive(p->scl, 0) || drive(p->sda, 0) || raise_clock(p->scl) ||
        drive(p->sda, 1)) return -1;
    half_cycle();
    return sample(p->sda) == 1 ? value : -1;
}
