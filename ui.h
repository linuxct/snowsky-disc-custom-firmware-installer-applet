#ifndef DISC_UI_H
#define DISC_UI_H

#include "../snowsky-disc-sdk/include/display.h"

enum { WHITE = 0xf3f7fa, MUTED = 0x98b2ca, GREEN = 0x6eebbd,
       AMBER = 0xffc674, RED = 0xff6b6b };

enum { MARQUEE_CHARS = 96, MARQUEE_STEP_MS = 110 };
void build_marquee(const char *text);
void draw_marquee(int top);
/* Ticks to hold the current frame; zero for a static line. */
int marquee_ticks(void);
void advance_marquee(void);
void draw_error_text(int top, const char *message);

#endif
