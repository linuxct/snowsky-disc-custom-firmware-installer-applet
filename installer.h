#ifndef DISC_INSTALLER_H
#define DISC_INSTALLER_H

#include <sys/stat.h>
#include "session.h"
#include "verify.h"

void dlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int current_version(struct versions *v);
int check_file(const char *path);
const char *open_packaged_recovery(struct image *image, int preview);
const char *find_ota(struct stat *source);
const char *card_status(const struct stat *source);
const char *stage_ota(const char *path, const struct stat *source, int version);

#endif
