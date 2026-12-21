#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include "panel.h"
#include "platform.h"
/* Use the pinned renderer, including its private face table. Only the
 * backing store changes: MainOS doesn't ship /usr/share/disc-recovery. */
#include "view.c"

extern const unsigned char nunito550[], nunito550_end[], nunito750[], nunito750_end[];
static int headless;

static void copy_preview(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *pixels) {
    lv_color_t *out = drv->user_data;
    int width = area->x2 - area->x1 + 1;
    for (int y = area->y1; y <= area->y2; ++y) {
        memcpy(out + y * 360 + area->x1, pixels, width * sizeof *pixels);
        pixels += width;
    }
    lv_disp_flush_ready(drv);
}

static lv_disp_drv_t preview_driver;

int panel_open(int preview) {
    headless = preview;
    if (preview) {
        lv_init();
        static lv_disp_draw_buf_t buffer;
        static lv_color_t lines[360 * 30];
        lv_disp_draw_buf_init(&buffer, lines, NULL, 360 * 30);
        lv_disp_drv_init(&preview_driver);
        preview_driver.hor_res = preview_driver.ver_res = 360;
        preview_driver.draw_buf = &buffer;
        preview_driver.flush_cb = copy_preview;
        preview_driver.user_data = calloc(360 * 360, sizeof(lv_color_t));
        if (!preview_driver.user_data || !lv_disp_drv_register(&preview_driver)) return -1;
    } else if (platform_open() || platform_open_controls()) return -1;
    for (size_t i = 0; i < sizeof fonts / sizeof *fonts; ++i) {
        int bold = !strcmp(fonts[i].name, FACE("750"));
        if (!bold && strcmp(fonts[i].name, FACE("550"))) return -1;
        fonts[i].mem = bold ? nunito750 : nunito550;
        fonts[i].mem_size = bold ? nunito750_end - nunito750 : nunito550_end - nunito550;
    }
    return view_init();
}

void panel_close(void) {
    if (headless) free(preview_driver.user_data);
    else platform_close();
}

int panel_preview(const struct page *p) {
    view_show(p, 0);
    const lv_color_t *pixel = preview_driver.user_data;
    if (printf("P6\n360 360\n255\n") < 0) return 1;
    for (int y = 0; y < 360; ++y) {
        unsigned char row[360 * 3];
        for (int x = 0; x < 360; ++x, ++pixel) {
            row[3*x] = pixel->ch.red;
            row[3*x+1] = pixel->ch.green;
            row[3*x+2] = pixel->ch.blue;
        }
        if (fwrite(row, sizeof row, 1, stdout) != 1) return 1;
    }
    return fflush(stdout) != 0;
}

static void tick(void) {
    struct timespec ts;
    static uint32_t last;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint32_t now = (uint32_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    if (last) lv_tick_inc(now - last);
    last = now;
    lv_timer_handler();
    usleep(10000);
}

int select_page(const struct page *p, int focus) {
    view_show(p, focus);
    platform_release();
    tick();
    uint32_t start = lv_tick_get();
    for (;;) {
        tick();
        if (p->confirm && lv_tick_elaps(start) >= 45000) return 0;
        enum key key = platform_poll();
        if (!platform_ready() || key == NAV_LOST) return -1;
        int tap = view_tapped();
        if (tap == SWIPE_NEXT) key = NAV_NEXT;
        if (tap == SWIPE_PREV) key = NAV_PREV;
        if (tap >= 0 && tap < p->count) {
            if (!p->confirm || !tap) return tap;
            /* Touch can focus a write, never authorize one. */
            focus = tap;
            platform_release();
        } else if (key == NAV_SELECT) return focus;
        else if (key == NAV_NEXT) focus = (focus + 1) % p->count;
        else if (key == NAV_PREV) focus = (focus + p->count - 1) % p->count;
        else continue;
        view_show(p, focus);
    }
}

struct work {
    const char *(*action)(void *);
    void *data;
    const char *error;
};

static void *run(void *arg) {
    struct work *w = arg;
    w->error = w->action(w->data);
    return NULL;
}

/* The UI thread never touches the card or NAND while the worker is live.
 * Block termination on BOTH threads, not just the one holding device_lock. */
const char *busy(const char *title, const char *text, const char *(*action)(void *), void *data) {
    view_busy(title, text);
    if (!platform_ready()) return "Display unavailable";
    sigset_t stop, previous;
    sigemptyset(&stop);
    sigaddset(&stop, SIGTERM);
    sigaddset(&stop, SIGQUIT);
    sigaddset(&stop, SIGINT);
    sigaddset(&stop, SIGHUP);
    if (pthread_sigmask(SIG_BLOCK, &stop, &previous)) return "Signal guard failed";
    struct work work = {action, data, "Cannot start operation"};
    pthread_t thread;
    if (!pthread_create(&thread, NULL, run, &work)) {
        int status;
        while ((status = pthread_tryjoin_np(thread, NULL)) == EBUSY) tick();
        if (status) abort(); /* Never resume the menu with a live writer. */
    }
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    return work.error;
}
