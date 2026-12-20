#ifndef DISC_DEVICE_H
#define DISC_DEVICE_H

/* One transaction per process, held until the reboot or aborted attempt. */
const char *device_lock(int in_recovery);
void device_unlock(void);
const char *check_power(void);

#endif
