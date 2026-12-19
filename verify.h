#ifndef DISC_VERIFY_H
#define DISC_VERIFY_H

struct versions { int main_os, recovery; };
/* Returns NULL on success, otherwise a short reason for the round screen. */
const char *verify_ota(const char *path, struct versions *target);

#endif
