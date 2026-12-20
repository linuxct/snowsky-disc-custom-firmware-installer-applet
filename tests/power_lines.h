/* I2C slaves for the recovery kernel with no adapter or power_supply.
 * Decode the wires rather than substituting a successful register read. */
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static int percent = 78, charger = 0, boost, absent, stuck, unstable;
static int clock_high = 1, data_high = 1, reply = 1;
static int active, pulse, byte, slave, reg_index, reading, sample_byte;

static int register_value(void) {
    if (slave == 0x64) {
        switch (reg_index) {
        case 0x00: return 0xa0;
        case 0x08: return 0;
        case 0xa7: return 0x0c;
        case 0x04: return unstable ? percent + (unstable++ & 1) : percent;
        }
    } else if (slave == 0x1a) {
        if (reg_index == 1) return boost ? 0x36 : 0x16;
        if (reg_index == 8) return charger;
    }
    abort();
}

static void line_change(int scl, const char *direction, size_t n) {
    int high = n == 2 && !memcmp(direction, "in", 2);
    assert(high || (n == 3 && !memcmp(direction, "low", 3)));
    if (!scl) {
        if (clock_high && high != data_high) {
            if (!high) { /* START or repeated START */
                assert(!active || (pulse == 19 && !reading));
                active = 1;
                pulse = byte = reading = 0;
            } else {
                assert(active && (pulse == 19 || absent));
                active = 0;
            }
        }
        data_high = high;
        return;
    }
    if (clock_high == high) return;
    clock_high = high;
    reply = 1;
    if (!high || !active) return;
    ++pulse;
    if (pulse == 9 || pulse == 18) {
        assert(data_high);
        if (pulse == 9) {
            reading = byte & 1;
            if (reading) {
                assert(slave == byte >> 1);
                sample_byte = register_value();
            } else {
                slave = byte >> 1;
                assert(slave == 0x64 || slave == 0x1a);
            }
        } else if (!reading) reg_index = byte;
        reply = absent || (reading && pulse == 18);
        byte = 0;
    } else if (pulse < 19) {
        if (reading) {
            assert(data_high);
            reply = (sample_byte >> (17 - pulse)) & 1;
        } else byte = (byte << 1) | data_high;
    } else assert(pulse == 19); /* No data byte may be written to a chip. */
}

static char line_value(int scl) {
    return '0' + (scl ? (clock_high && !stuck) : (data_high && reply));
}
