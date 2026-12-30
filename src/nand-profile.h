/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef DISC_NAND_PROFILE_H
#define DISC_NAND_PROFILE_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/klog.h>

struct disc_profile { uint16_t id; uint8_t spare, ecc_max; };
static const struct disc_profile disc_profiles[] = {
#define NAND(id, oob, ecc, bits, bad, addr, planes) {id, oob, ecc},
#include "nand_profiles.h"
#undef NAND
};
#define DISC_PROFILE_COUNT (sizeof disc_profiles / sizeof *disc_profiles)
#define DISC_PROBE_PREFIX "Found Supported device, id_manufactory"

/* The bound SFC driver publishes ecc_max - 1. A rotated or unavailable
 * kernel log leaves a set of possible devices, never an inferred ID. */
struct disc_nand { unsigned id, spare, strength; };

static inline int disc_nand_matches(const struct disc_nand *profile, const struct disc_profile *candidate) {
    return (!profile->id || profile->id == candidate->id) && profile->spare == candidate->spare &&
           profile->strength == candidate->ecc_max - 1u;
}

static inline unsigned disc_probe_id(const char *text) {
    char expected[96];
    for (unsigned i = 0; i < DISC_PROFILE_COUNT; ++i) {
        unsigned id = disc_profiles[i].id;
        snprintf(expected, sizeof expected, DISC_PROBE_PREFIX " = 0x%02x, id_device = 0x%02x",
                 id >> 8, id & 255);
        if (!strcmp(text, expected)) return id;
    }
    return 0;
}

static inline const char *disc_nand_probe(unsigned spare, char *log, size_t capacity, struct disc_nand *out) {
    enum { READ_ALL = 3 };
    int n = klogctl(READ_ALL, log, capacity - 1);
    unsigned id = 0;
    if (n > 0) {
        if ((size_t)n == capacity - 1) return "Incomplete NAND probe log";
        /* Resume can repeat the probe. Never let a malformed, conflicting
         * or unknown ID fall through to the missing-log path. */
        for (int i = 0; i < n; ++i) if (!log[i]) log[i] = '?';
        log[n] = 0;
        char *line;
        while ((line = strsep(&log, "\n"))) {
            char *text = strstr(line, DISC_PROBE_PREFIX);
            if (!text) continue;
            unsigned found = disc_probe_id(text);
            if (strncmp(line, "<6>", 3) || !log || !found || (id && found != id)) {
                fprintf(stderr, "Conflicting NAND probe: %.96s\n", text);
                return "Unexpected NAND ID";
            }
            id = found;
        }
    }
    FILE *f = fopen("/sys/class/mtd/mtd0/ecc_strength", "re");
    if (!f) return "Cannot read NAND profile";
    int strength = fgetc(f);
    int ok = strength >= '0' && strength <= '9' && fgetc(f) == '\n' &&
             fgetc(f) == EOF && !ferror(f);
    if (fclose(f) || !ok) return "Cannot read NAND profile";
    *out = (struct disc_nand){id, spare, strength - '0'};
    fprintf(stderr, "NAND probe=%04x spare=%u ECC strength=%u\n", id, spare, out->strength);
    for (unsigned i = 0; i < DISC_PROFILE_COUNT; ++i)
        if (disc_nand_matches(out, &disc_profiles[i])) return NULL;
    return "Unexpected NAND profile";
}

/* ids comes from the verified release, not the card. Require coverage of
 * every possible part, including when several parts have identical ECC. */
static inline const char *disc_kernel_check(const struct disc_nand *profile, const char *ids) {
    int match = 0;
    for (unsigned i = 0; i < DISC_PROFILE_COUNT; ++i) {
        const struct disc_profile *candidate = &disc_profiles[i];
        if (!disc_nand_matches(profile, candidate)) continue;
        char hex[5];
        snprintf(hex, sizeof hex, "%04x", candidate->id);
        const char *p = ids;
        while (strncmp(p, hex, 4) || (p[4] && p[4] != ',')) {
            p = strchr(p, ',');
            if (!p) return profile->id ? "Kernel lacks NAND support" : "Need NAND ID - restart player";
            ++p;
        }
        match = 1;
    }
    return match ? NULL : "Unexpected NAND profile";
}

#endif
