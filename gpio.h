#ifndef DISC_GPIO_H
#define DISC_GPIO_H

int gpio_write(const char *path, const char *value);

struct power_pin { int direction, value; };
struct power_pins { struct power_pin scl, sda; };

int power_pins_open(struct power_pins *pins);
void power_pins_close(struct power_pins *pins);
int power_pins_read(const struct power_pins *pins, unsigned address, unsigned reg);

#endif
