#include <string.h>
#include "ui.h"

/* The SDK renders six 2px columns per glyph. Keep the 25-character
 * window aligned to whole glyphs, including at the two turning points. */
enum { CELL = 6, WINDOW = 25 * CELL, HOLD_TICKS = 8 };
static unsigned columns[MARQUEE_CHARS * CELL];
static int words, start, step;

void build_marquee(const char *text) {
    words = screen_text_buf(columns, MARQUEE_CHARS * CELL, text);
    start = 0;
    step = CELL;
}

void draw_marquee(int top) {
    screen_blit(columns, words, start, words < WINDOW ? words : WINDOW, top, WHITE);
}

int marquee_ticks(void) {
    if (words <= WINDOW) return 0;
    return start == 0 || start == words - WINDOW ? HOLD_TICKS : 1;
}

void advance_marquee(void) {
    if (words <= WINDOW) return;
    start += step;
    if (start == 0 || start == words - WINDOW) step = -step;
}

/* Keep diagnostics readable on the round panel instead of shrinking them. */
void draw_error_text(int top, const char *message) {
    enum { WIDTH = 24 };
    size_t len = strlen(message);
    if (len <= WIDTH) {
        screen_text(180, top, 2, WHITE, message);
        return;
    }
    size_t split = WIDTH;
    while (split && message[split] != ' ') --split;
    if (!split) split = WIDTH;
    char first[WIDTH + 1];
    memcpy(first, message, split);
    first[split] = 0;
    screen_text(180, top - 12, 2, WHITE, first);
    screen_text(180, top + 12, 2, WHITE, message + split + (message[split] == ' '));
}
