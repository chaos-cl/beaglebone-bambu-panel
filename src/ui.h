#ifndef UI_H
#define UI_H
/* LVGL front-end: 480x272 landscape layout drawn on the Linux framebuffer, touch via evdev. */
#include "state.h"

/* Bring up LVGL on cfg->fb_device (16bpp) or, when headless != 0 or the device is not
 * usable, on a RAM back buffer; touch comes from cfg->evdev_device ("auto" = scan). */
int  ui_init(const bp_config *cfg, int headless);
/* LVGL main loop (only thread that ever touches LVGL); returns when g_running becomes 0. */
void ui_run(void);
/* Tear down. With screenshot_ppm and a headless display, write the last frame as PPM. */
void ui_shutdown(const char *screenshot_ppm);

#endif
