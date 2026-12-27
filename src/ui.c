/* bambu-panel: LVGL UI — fbdev display, FT5x06/evdev touch, lvmon-style light theme.
 * The only translation unit that calls LVGL; everything runs on the main thread.
 *
 * Pages: main print monitor + a WiFi settings page (connman over D-Bus, see wifi.c),
 * switched with a slide animation. Text is rendered with WenQuanYi Micro Hei through
 * LVGL's FreeType backend, so any CJK content (file names, SSIDs, labels) renders. */
#include "ui.h"
#include "log.h"
#include "mqtt_client.h"
#include "theme.h"
#include "touch_ft5x06.h"
#include "wifi.h"
#include "src/extra/libs/freetype/lv_freetype.h"

#include <lvgl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define SCR_W          480
#define SCR_H          272
#define TOP_H          36
#define BOTTOM_H       44     /* bottom buttons are 44 px tall (touch target >= 44 px) */
#define BODY_TOP       (TOP_H + 6)
#define BODY_H         (SCR_H - TOP_H - BOTTOM_H - 8)
#define DRAW_BUF_LINES 48
#define REFRESH_MS     500
#define AMS_BLOCKS     (BP_MAX_AMS * BP_TRAYS_PER_AMS)
#define DEGREE         "\xC2\xB0"   /* UTF-8 degree sign */
#define TOUCH_CAL_FILE "/etc/bambu-panel/touch-cal.conf"
#define FONT_PATH      "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc"

/* palette shortcuts into the light theme */
#define T        (theme_cur())
#define C_BG_TOP    (T->bg_top)
#define C_BG_BOT    (T->bg_bot)
#define C_CARD      (T->card)
#define C_CARD_BOR  (T->card_border)
#define C_TEXT      (T->text)
#define C_DIM       (T->text_dim)
#define C_LINE      (T->line)
#define C_ACCENT    (T->accent)
#define C_ON_ACC    (T->on_accent)
#define C_PILL      (T->pill_bg)
#define C_TRACK     (T->track)
#define C_ROWSEL    (T->row_sel)
#define C_BAD       (T->bad)
#define C_WARN      (T->warn)
#define C_OK        (T->ok)

/* ---- display: Linux framebuffer, or a RAM buffer in headless mode ---- */
struct fbdev {
    int fd;
    uint8_t *mem;
    int w, h, stride;
    int headless;
};
static struct fbdev s_fb;

/* ---- touch: user-space FT5x06 (i2c) or evdev ---- */
struct evdev {
    int fd;               /* /dev/input/eventN, unused in ft (i2c) mode */
    int ft_mode;          /* nonzero: user-space FT5x06 driver on an i2c bus */
    ft_dev ft;
    int has_btn;
    int min_x, max_x, min_y, max_y;
    int swap, inv_x, inv_y;
    int raw_x, raw_y;
    int x, y, pressed;
};
static struct evdev s_touch = { .fd = -1 };

static lv_disp_draw_buf_t s_draw_buf;
static lv_color_t s_buf1[SCR_W * DRAW_BUF_LINES];
static lv_color_t s_buf2[SCR_W * DRAW_BUF_LINES];
static lv_disp_drv_t s_disp_drv;
static lv_indev_drv_t s_indev_drv;

/* ---- fonts: WenQuanYi Micro Hei via FreeType, Montserrat for LVGL symbols ---- */
static lv_font_t *s_f14, *s_f16, *s_f20, *s_f28, *s_f44;
#define F14 s_f14
#define F16 s_f16
#define F20 s_f20
#define F28 s_f28
#define F44 s_f44

/* last values drawn, so unchanged widgets are not redrawn */
static struct {
    char badge[16], file[256], pct[8], layer[24], eta[48], noz[24], bed[24], ams_info[48], ph[32];
    int mqtt, lights, bar;
    int ams_shown;
    uint8_t *ph_img;
} c;

/* ======================= console ======================= */
/* The LCD is also the kernel text console (tty1): switch it to graphics mode so neither
 * the blinking cursor nor kernel messages are painted over the UI. */
static int s_tty = -1;

static void console_takeover(void)
{
    s_tty = open("/dev/tty1", O_RDWR | O_NONBLOCK);
    if (s_tty >= 0 && ioctl(s_tty, KDSETMODE, KD_GRAPHICS) != 0) {
        close(s_tty);
        s_tty = -1;
    }
    FILE *f = fopen("/sys/class/graphics/fbcon/cursor_blink", "w");
    if (f) {
        fputs("0", f);
        fclose(f);
    }
}

static void console_release(void)
{
    if (s_tty >= 0) {
        ioctl(s_tty, KDSETMODE, KD_TEXT);
        close(s_tty);
        s_tty = -1;
    }
}

/* ======================= framebuffer ======================= */
static int fb_open(struct fbdev *fb, const char *dev)
{
    memset(fb, 0, sizeof *fb);
    fb->fd = -1;
    fb->w = SCR_W;
    fb->h = SCR_H;
    fb->stride = SCR_W * 2;

    if (dev && strcmp(dev, "headless") != 0) {
        int fd = open(dev, O_RDWR);
        if (fd < 0) {
            LOGW("fb: cannot open %s (%s), running headless", dev, strerror(errno));
        } else {
            struct fb_var_screeninfo v;
            struct fb_fix_screeninfo f;
            if (ioctl(fd, FBIOGET_VSCREENINFO, &v) != 0 || ioctl(fd, FBIOGET_FSCREENINFO, &f) != 0 ||
                v.bits_per_pixel != 16 || v.xres == 0 || v.yres == 0) {
                LOGW("fb: %s is not a usable 16bpp framebuffer, running headless", dev);
                close(fd);
            } else {
                size_t len = f.smem_len ? f.smem_len : (size_t)f.line_length * v.yres_virtual;
                void *mem = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                if (mem == MAP_FAILED) {
                    LOGW("fb: mmap %s failed (%s), running headless", dev, strerror(errno));
                    close(fd);
                } else {
                    fb->fd = fd;
                    fb->mem = mem;
                    fb->w = (int)v.xres;
                    fb->h = (int)v.yres;
                    fb->stride = f.line_length ? (int)f.line_length : (int)v.xres * 2;
                    LOGI("fb: %s %dx%d %dbpp stride %d", dev, fb->w, fb->h, v.bits_per_pixel, fb->stride);
                    ioctl(fd, FBIOBLANK, 0);   /* unblank, ignore errors */
                    console_takeover();
                }
            }
        }
    }
    if (fb->fd < 0) {
        fb->headless = 1;
        fb->mem = calloc(1, (size_t)fb->stride * fb->h);
        if (!fb->mem) return -1;
    }
    return 0;
}

static void fb_flush(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_p)
{
    struct fbdev *fb = drv->user_data;
    int32_t w = area->x2 - area->x1 + 1;
    int32_t h = area->y2 - area->y1 + 1;
    if (area->x1 + w > fb->w) w = fb->w - area->x1;
    for (int32_t y = 0; y < h && area->y1 + y < fb->h; y++)
        memcpy(fb->mem + (size_t)(area->y1 + y) * fb->stride + (size_t)area->x1 * 2,
               color_p + (size_t)y * (area->x2 - area->x1 + 1), (size_t)w * 2);
    lv_disp_flush_ready(drv);
}

/* ======================= touch: FT5x06 or evdev ======================= */
static int evdev_probe(int fd)
{
    uint8_t abs[ABS_MAX / 8 + 1] = {0}, key[KEY_MAX / 8 + 1] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs), abs) < 0 || ioctl(fd, EVIOCGBIT(EV_KEY, sizeof key), key) < 0)
        return 0;
    int ax = abs[ABS_X / 8] & (1 << (ABS_X % 8));
    int ay = abs[ABS_Y / 8] & (1 << (ABS_Y % 8));
    int pres = abs[ABS_PRESSURE / 8] & (1 << (ABS_PRESSURE % 8));
    s_touch.has_btn = key[BTN_TOUCH / 8] & (1 << (BTN_TOUCH % 8));
    return ax && ay && (s_touch.has_btn || pres);
}

static int ft5x06_open(struct evdev *e, const char *spec)
{
    if (ft_open(&e->ft, spec) != 0) return -1;
    ft_load_calibration(&e->ft, TOUCH_CAL_FILE);
    e->ft_mode = 1;
    return 0;
}

static int evdev_open(struct evdev *e, const char *dev)
{
    if (strncmp(dev, "i2c", 3) == 0)
        return ft5x06_open(e, dev);
    if (strcmp(dev, "auto") != 0) {
        int fd = open(dev, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            LOGW("touch: cannot open %s (%s), touch disabled", dev, strerror(errno));
            return -1;
        }
        if (!evdev_probe(fd)) {
            LOGW("touch: %s has no absolute touch axes, touch disabled", dev);
            close(fd);
            return -1;
        }
        e->fd = fd;
    } else {
        /* auto: the capacitive panel first, then /dev/input/event* (resistive ti-tsc) */
        if (ft5x06_open(e, "auto") == 0) return 0;
        char path[32];
        for (int i = 0; i < 10 && e->fd < 0; i++) {
            snprintf(path, sizeof path, "/dev/input/event%d", i);
            int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) continue;
            if (evdev_probe(fd)) e->fd = fd;
            else close(fd);
        }
        if (e->fd < 0) {
            LOGW("touch: no touch device found, touch disabled");
            return -1;
        }
    }
    char name[64] = "";
    struct input_absinfo ai;
    ioctl(e->fd, EVIOCGNAME(sizeof name - 1), name);
    if (ioctl(e->fd, EVIOCGABS(ABS_X), &ai) == 0) { e->min_x = ai.minimum; e->max_x = ai.maximum; }
    if (ioctl(e->fd, EVIOCGABS(ABS_Y), &ai) == 0) { e->min_y = ai.minimum; e->max_y = ai.maximum; }
    if (e->max_x <= e->min_x) { e->min_x = 0; e->max_x = 4095; }
    if (e->max_y <= e->min_y) { e->min_y = 0; e->max_y = 4095; }
    LOGI("touch: %s (%s) x=%d..%d y=%d..%d", name, dev, e->min_x, e->max_x, e->min_y, e->max_y);
    return 0;
}

static void evdev_poll(struct evdev *e)
{
    if (e->ft_mode) {
        int x, y;
        if (ft_poll(&e->ft, &x, &y) == 1) {
            e->x = x;
            e->y = y;
            e->pressed = 1;
        } else {
            e->pressed = 0;
        }
        return;
    }
    struct input_event ev;
    int press = -1;
    while (read(e->fd, &ev, sizeof ev) == sizeof ev) {
        if (ev.type == EV_ABS) {
            if (ev.code == ABS_X) e->raw_x = ev.value;
            else if (ev.code == ABS_Y) e->raw_y = ev.value;
            else if (ev.code == ABS_PRESSURE && !e->has_btn) press = ev.value > 0;
        } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
            press = ev.value;
        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
            int down = press >= 0 ? press : e->pressed;
            if (down) {
                int x = (int)((long)(e->raw_x - e->min_x) * (s_fb.w - 1) / (e->max_x - e->min_x + 1));
                int y = (int)((long)(e->raw_y - e->min_y) * (s_fb.h - 1) / (e->max_y - e->min_y + 1));
                if (e->swap) { int t = x; x = y; y = t; }
                if (e->inv_x) x = s_fb.w - 1 - x;
                if (e->inv_y) y = s_fb.h - 1 - y;
                e->x = x < 0 ? 0 : (x >= s_fb.w ? s_fb.w - 1 : x);
                e->y = y < 0 ? 0 : (y >= s_fb.h ? s_fb.h - 1 : y);
            }
            if (press >= 0) e->pressed = press;
            press = -1;
        }
    }
}

static void indev_read_cb(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    struct evdev *e = drv->user_data;
    if (e->ft_mode || e->fd >= 0) evdev_poll(e);   /* ft mode uses e->ft.fd, not e->fd */
    data->point.x = e->x;
    data->point.y = e->y;
    data->state = e->pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

/* ======================= widget helpers (lvmon style) ======================= */
static lv_obj_t *mk_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE);
    return l;
}

static void set_text(lv_obj_t *lbl, const char *txt)
{
    if (lbl && strcmp(lv_label_get_text(lbl), txt) != 0) lv_label_set_text(lbl, txt);
}

/* plain, non-scrolling, non-clickable box; LVGL v8 makes base objects clickable by
 * default and decorative parts must not swallow touches */
static void boxify(lv_obj_t *o)
{
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_outline_width(o, 0, 0);
}

/* lvmon card: rounded, white, hairline border, soft shadow */
static lv_obj_t *mk_card(lv_obj_t *parent, int x, int y, int w, int h, int radius)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_pos(card, x, y);
    lv_obj_set_size(card, w, h);
    lv_obj_set_style_bg_color(card, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, radius, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(C_CARD_BOR), 0);
    lv_obj_set_style_shadow_width(card, 10, 0);
    lv_obj_set_style_shadow_color(card, lv_color_hex(T->shadow), 0);
    lv_obj_set_style_shadow_opa(card, (lv_opa_t)T->shadow_opa, 0);
    lv_obj_set_style_shadow_ofs_y(card, 3, 0);
    boxify(card);
    return card;
}

/* jelly press feedback: sink on press, springy overshoot back on release */
static void anim_translate_y(void *var, int32_t v) { lv_obj_set_style_translate_y((lv_obj_t *)var, v, 0); }

static void press_fx_cb(lv_event_t *e)
{
    lv_obj_t *o = lv_event_get_target(e);
    int32_t cur = lv_obj_get_style_translate_y(o, 0);
    lv_anim_del(o, anim_translate_y);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, o);
    lv_anim_set_exec_cb(&a, anim_translate_y);
    if (lv_event_get_code(e) == LV_EVENT_PRESSED) {
        lv_anim_set_values(&a, cur, 3);
        lv_anim_set_time(&a, 80);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    } else {
        lv_anim_set_values(&a, cur, 0);
        lv_anim_set_time(&a, 300);
        lv_anim_set_path_cb(&a, lv_anim_path_overshoot);
    }
    lv_anim_start(&a);
}

static void mk_press_fx(lv_obj_t *obj)
{
    lv_obj_add_event_cb(obj, press_fx_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(obj, press_fx_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(obj, press_fx_cb, LV_EVENT_PRESS_LOST, NULL);
}

/* pill button with centred label */
static lv_obj_t *mk_pill(lv_obj_t *parent, int x, int y, int w, int h, const char *txt,
                         const lv_font_t *font, uint32_t bg, uint32_t fg, lv_event_cb_t cb, void *ud)
{
    lv_obj_t *b = lv_obj_create(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_radius(b, h / 2, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_border_color(b, lv_color_hex(C_CARD_BOR), 0);
    boxify(b);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *l = mk_label(b, font, fg, txt);
    lv_obj_center(l);
    mk_press_fx(b);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
    return b;
}

static void set_enabled(lv_obj_t *btn, int enabled)
{
    if (enabled) lv_obj_clear_state(btn, LV_STATE_DISABLED);
    else lv_obj_add_state(btn, LV_STATE_DISABLED);
}

static int clicked(lv_event_t *e)
{
    return !lv_obj_has_state(lv_event_get_target(e), LV_STATE_DISABLED);
}

/* ======================= pages ======================= */
enum { UI_PAGE_MAIN = 0, UI_PAGE_WIFI, UI_PAGE_COUNT };

static lv_obj_t *g_root;
static lv_obj_t *g_page[UI_PAGE_COUNT];
static int g_cur_page = UI_PAGE_MAIN;
static uint32_t g_scan_until;
static lv_obj_t *m_wifi_chip, *m_wifi_txt, *m_wifi_dot;

static void anim_x(void *var, int32_t v) { lv_obj_set_style_translate_x((lv_obj_t *)var, v, 0); }

static void nav_done(lv_anim_t *a)
{
    int prev = (int)(intptr_t)a->user_data;
    if (prev >= 0 && prev < UI_PAGE_COUNT && prev != g_cur_page)
        lv_obj_add_flag(g_page[prev], LV_OBJ_FLAG_HIDDEN);
}

static void show_page(int idx, int dir)
{
    if (idx < 0 || idx >= UI_PAGE_COUNT || idx == g_cur_page) return;
    int prev = g_cur_page;
    g_cur_page = idx;

    lv_obj_t *np = g_page[idx], *op = g_page[prev];
    lv_anim_del(np, anim_x);
    lv_anim_del(op, anim_x);
    lv_obj_clear_flag(np, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_translate_x(np, dir >= 0 ? SCR_W : -SCR_W, 0);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, np);
    lv_anim_set_exec_cb(&a, anim_x);
    lv_anim_set_values(&a, dir >= 0 ? SCR_W : -SCR_W, 0);
    lv_anim_set_time(&a, 320);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_deleted_cb(&a, nav_done);
    lv_anim_set_user_data(&a, (void *)(intptr_t)prev);
    lv_anim_start(&a);

    lv_anim_init(&a);
    lv_anim_set_var(&a, op);
    lv_anim_set_exec_cb(&a, anim_x);
    lv_anim_set_values(&a, 0, dir >= 0 ? -SCR_W : SCR_W);
    lv_anim_set_time(&a, 320);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

static lv_obj_t *mk_page(int idx)
{
    lv_obj_t *p = lv_obj_create(g_root);
    g_page[idx] = p;
    lv_obj_set_pos(p, 0, 0);
    lv_obj_set_size(p, SCR_W, SCR_H);
    lv_obj_set_style_bg_opa(p, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(p, 0, 0);
    boxify(p);
    lv_obj_add_flag(p, LV_OBJ_FLAG_CLICKABLE);   /* swallow stray taps */
    return p;
}

/* ======================= dialogs ======================= */
static lv_obj_t *g_modal;        /* full-screen overlay on lv_layer_top() */
static lv_obj_t *g_modal_ta;
static lv_obj_t *g_modal_kb;
static char g_modal_path[152];

static void modal_close(void)
{
    if (!g_modal) return;
    lv_obj_del(g_modal);
    g_modal = NULL;
    g_modal_ta = NULL;
    g_modal_kb = NULL;
}

/* dimmed full-screen layer that swallows stray taps */
static lv_obj_t *modal_scrim(void)
{
    modal_close();
    lv_obj_t *ov = lv_obj_create(lv_layer_top());
    g_modal = ov;
    lv_obj_set_pos(ov, 0, 0);
    lv_obj_set_size(ov, SCR_W, SCR_H);
    lv_obj_set_style_bg_color(ov, lv_color_hex(T->scrim), 0);
    lv_obj_set_style_bg_opa(ov, (lv_opa_t)T->scrim_opa, 0);
    lv_obj_set_style_border_width(ov, 0, 0);
    boxify(ov);
    lv_obj_add_flag(ov, LV_OBJ_FLAG_CLICKABLE);
    return ov;
}

static void dialog_close_cb(lv_event_t *e) { (void)e; modal_close(); }

static void on_details_refresh_cb(lv_event_t *e)
{
    (void)e;
    LOGI("ui: refresh requested (pushall)");
    mqtt_send(MQTT_CMD_PUSHALL);
    modal_close();
}
static lv_obj_t *ui_badge, *ui_badge_lbl, *ui_file_lbl, *ui_led;
static lv_obj_t *ui_lamp_pill, *ui_lamp_knob;
static lv_obj_t *ui_img, *ui_placeholder;
static lv_obj_t *ui_pct, *ui_layer_val, *ui_bar, *ui_eta, *ui_noz_val, *ui_bed_val;
static lv_obj_t *ui_ams_blk[AMS_BLOCKS], *ui_ams_info;
static lv_obj_t *ui_speed_pill, *ui_env_lbl;
static lv_obj_t *ui_btn_pause, *ui_btn_stop;
static lv_img_dsc_t ui_img_dsc;
static uint8_t *ui_img_data;

/* ======================= button callbacks ======================= */
static void on_pause_cb(lv_event_t *e)
{
    if (!clicked(e)) return;
    pthread_mutex_lock(&g_state_mtx);
    int paused = state_is_paused(&g_state);
    int running = state_is_printing(&g_state);
    pthread_mutex_unlock(&g_state_mtx);
    if (paused)       { LOGI("ui: resume tapped"); mqtt_send(MQTT_CMD_RESUME); }
    else if (running) { LOGI("ui: pause tapped"); mqtt_send(MQTT_CMD_PAUSE); }
}

static void on_stop_confirm_cb(lv_event_t *e)
{
    (void)e;
    modal_close();
    LOGI("ui: stop confirmed by user");
    mqtt_send(MQTT_CMD_STOP);
}

static void on_stop_cb(lv_event_t *e)
{
    if (!clicked(e)) return;
    LOGI("ui: stop tapped, asking for confirmation");
    lv_obj_t *ov = modal_scrim();
    lv_obj_t *box = lv_obj_create(ov);
    lv_obj_set_size(box, 330, 150);
    lv_obj_center(box);
    lv_obj_set_style_bg_color(box, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, 16, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_border_color(box, lv_color_hex(C_CARD_BOR), 0);
    boxify(box);
    lv_obj_add_flag(box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *t = mk_label(box, F20, C_TEXT, "停止打印？");
    lv_obj_set_pos(t, 20, 14);
    lv_obj_t *b = mk_label(box, F14, C_DIM, "当前任务将被中止，\n此操作无法撤销。");
    lv_obj_set_pos(b, 20, 46);
    mk_pill(box, 20, 96, 130, 40, "取消", F16, C_PILL, C_TEXT, dialog_close_cb, NULL);
    lv_obj_t *sb = mk_pill(box, 164, 96, 140, 40, "停止", F16, C_BAD, C_ON_ACC, on_stop_confirm_cb, NULL);
    (void)sb;
}

static void on_lamp_cb(lv_event_t *e)
{
    (void)e;
    pthread_mutex_lock(&g_state_mtx);
    int on = g_state.lights_on;
    pthread_mutex_unlock(&g_state_mtx);
    LOGI("ui: lamp tapped -> %s", on ? "off" : "on");
    mqtt_send(on ? MQTT_CMD_LIGHT_OFF : MQTT_CMD_LIGHT_ON);
}

/* cycle through the print speed gears: silent -> standard -> sport -> silent */
static void on_speed_cb(lv_event_t *e)
{
    (void)e;
    pthread_mutex_lock(&g_state_mtx);
    int lvl = g_state.speed_level;
    pthread_mutex_unlock(&g_state_mtx);
    if (lvl < 1 || lvl > 3) lvl = 2;
    int next = lvl % 3 + 1;
    LOGI("ui: speed %d -> %d", lvl, next);
    mqtt_send(next == 1 ? MQTT_CMD_SPEED_SILENT : next == 2 ? MQTT_CMD_SPEED_NORMAL : MQTT_CMD_SPEED_SPORT);
}

static const char *speed_text(int lvl)
{
    switch (lvl) {
    case 1: return "静音";
    case 2: return "标准";
    case 3: return "狂暴";
    default: return "速度";
    }
}

static void on_details_cb(lv_event_t *e)
{
    if (!clicked(e)) return;
    LOGI("ui: details tapped");
    bp_state s;
    pthread_mutex_lock(&g_state_mtx);
    s = g_state;
    pthread_mutex_unlock(&g_state_mtx);

    const char *base = strrchr(s.gcode_file, '/');
    base = base ? base + 1 : s.gcode_file;
    char ams[64] = "无";
    if (s.ams_count > 0)
        snprintf(ams, sizeof ams, "%d 个料仓%d 槽位", s.ams_count, s.ams[0].tray_count);
    char hms[96] = "无";
    if (s.hms_count > 0) {
        hms[0] = 0;
        for (int i = 0; i < s.hms_count; i++) snprintf(hms + strlen(hms), sizeof hms - strlen(hms), "%s%s", i ? ", " : "", s.hms[i]);
    }
    char body[640];
    snprintf(body, sizeof body,
             "文件: %s\n"
             "状态: %s   层 %d / %d   %d%%\n"
             "喷头 %d / %d" DEGREE "C   热床 %d / %d" DEGREE "C\n"
             "舱温 %.0f" DEGREE "C   散热风扇 %d%%   速度: %s\n"
             "AMS: %s\n"
             "HMS: %s\n"
             "固件: %s   MQTT: %s",
             *base ? base : "-", s.gcode_state, s.layer_num, s.total_layer_num, s.mc_percent,
             (int)(s.nozzle_temper + 0.5), s.nozzle_target, (int)(s.bed_temper + 0.5), s.bed_target,
             s.chamber_temper, s.cooling_fan, speed_text(s.speed_level),
             ams, hms, s.firmware[0] ? s.firmware : "-", s.mqtt_connected ? "已连接" : "未连接");

    lv_obj_t *ov = modal_scrim();
    lv_obj_t *box = lv_obj_create(ov);
    lv_obj_set_size(box, 440, 224);
    lv_obj_center(box);
    lv_obj_set_style_bg_color(box, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, 16, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_border_color(box, lv_color_hex(C_CARD_BOR), 0);
    boxify(box);
    lv_obj_add_flag(box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *t = mk_label(box, F20, C_TEXT, "任务详情");
    lv_obj_set_pos(t, 18, 12);
    lv_obj_t *b = mk_label(box, F14, C_TEXT, body);
    lv_label_set_long_mode(b, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(b, 404);
    lv_obj_set_pos(b, 18, 42);
    mk_pill(box, 16, 172, 130, 38, "关闭", F16, C_PILL, C_TEXT, dialog_close_cb, NULL);
    mk_pill(box, 162, 172, 130, 38, "刷新", F16, C_ACCENT, C_ON_ACC, on_details_refresh_cb, NULL);
}

/* ======================= thumbnail ======================= */
static int is_3mf(const char *s)
{
    size_t n = strlen(s);
    return n > 4 && !strcasecmp(s + n - 4, ".3mf");
}

static void apply_thumb(uint8_t *data, int w, int h)
{
    free(ui_img_data);
    ui_img_data = data;
    ui_img_dsc.header.always_zero = 0;
    ui_img_dsc.header.cf = LV_IMG_CF_TRUE_COLOR_ALPHA;
    ui_img_dsc.header.w = (uint32_t)w;
    ui_img_dsc.header.h = (uint32_t)h;
    ui_img_dsc.data_size = (uint32_t)w * h * 3;
    ui_img_dsc.data = data;
    lv_img_set_src(ui_img, &ui_img_dsc);
    lv_obj_clear_flag(ui_img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui_placeholder, LV_OBJ_FLAG_HIDDEN);
}

/* ======================= periodic refresh (main page) ======================= */
#define CACHE(field, src) snprintf(c.field, sizeof c.field, "%.*s", (int)sizeof c.field - 1, src)

static void refresh_cb(lv_timer_t *t)
{
    (void)t;
    bp_state s;
    uint8_t *thumb = NULL;
    int tw = 0, th = 0, clear = 0;
    pthread_mutex_lock(&g_state_mtx);
    s = g_state;
    thumb = g_state.thumb_pending;
    tw = g_state.thumb_w;
    th = g_state.thumb_h;
    g_state.thumb_pending = NULL;
    clear = g_state.thumb_clear;      /* job has no picture (or download failed) */
    g_state.thumb_clear = 0;
    pthread_mutex_unlock(&g_state_mtx);
    if (thumb) apply_thumb(thumb, tw, th);
    else if (clear && ui_img_data) {
        /* drop the stale thumbnail of a previous job instead of showing it */
        free(ui_img_data);
        ui_img_data = NULL;
        lv_obj_add_flag(ui_img, LV_OBJ_FLAG_HIDDEN);
        c.ph_img = NULL;
        c.ph[0] = 0;                  /* force the placeholder refresh below */
    }

    char buf[96];

    /* status badge */
    const char *badge = "IDLE";
    uint32_t color = C_DIM;
    if (s.hms_count > 0 || s.print_error)  { badge = "HMS";      color = C_BAD; }
    else if (!strcmp(s.gcode_state, "RUNNING")) { badge = "PRINTING"; color = C_OK; }
    else if (!strcmp(s.gcode_state, "PAUSE"))   { badge = "PAUSED";   color = C_WARN; }
    else if (!strcmp(s.gcode_state, "FINISH"))  { badge = "FINISH";   color = C_ACCENT; }
    else if (!strcmp(s.gcode_state, "FAILED"))  { badge = "FAILED";   color = C_BAD; }
    if (strcmp(c.badge, badge)) {
        CACHE(badge, badge);
        set_text(ui_badge_lbl, badge);
        lv_obj_set_style_bg_color(ui_badge, lv_color_hex(color), 0);
    }

    /* file name (marquee when too long) + thumbnail placeholder text */
    const char *base = strrchr(s.gcode_file, '/');
    base = base ? base + 1 : s.gcode_file;
    snprintf(buf, sizeof buf, "%s", *base ? base : "暂无打印任务");
    if (strcmp(c.file, buf)) {
        CACHE(file, buf);
        set_text(ui_file_lbl, buf);
    }
    const char *ph = "暂无打印任务";
    if (*s.gcode_file && !ui_img_data) ph = is_3mf(s.gcode_file) ? "缩略图加载中…" : "无缩略图";
    if (strcmp(c.ph, ph) || ui_img_data != c.ph_img) {
        CACHE(ph, ph);
        c.ph_img = ui_img_data;
        set_text(ui_placeholder, ph);
        if (ui_img_data) lv_obj_add_flag(ui_placeholder, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_clear_flag(ui_placeholder, LV_OBJ_FLAG_HIDDEN);
    }

    /* MQTT indicator + lamp switch */
    if (c.mqtt != s.mqtt_connected) {
        c.mqtt = s.mqtt_connected;
        lv_obj_set_style_bg_color(ui_led, lv_color_hex(s.mqtt_connected ? C_OK : C_BAD), 0);
    }
    if (c.lights != s.lights_on + 1) {
        c.lights = s.lights_on + 1;
        lv_obj_set_x(ui_lamp_knob, s.lights_on ? 18 : 2);
        lv_obj_set_style_bg_color(ui_lamp_pill, lv_color_hex(s.lights_on ? C_OK : C_TRACK), 0);
    }

    /* progress, layers, ETA */
    int printing = state_is_printing(&s) || state_is_paused(&s);
    int pct = (s.have & BP_HAVE_PROGRESS) ? s.mc_percent : -1;
    if (pct < 0) strcpy(buf, "--"); else snprintf(buf, sizeof buf, "%d%%", pct);
    if (strcmp(c.pct, buf)) { CACHE(pct, buf); set_text(ui_pct, buf); }
    if (c.bar != pct) { c.bar = pct; lv_bar_set_value(ui_bar, pct < 0 ? 0 : pct, LV_ANIM_OFF); }
    if (s.have & BP_HAVE_LAYERS) snprintf(buf, sizeof buf, "%d / %d", s.layer_num, s.total_layer_num);
    else strcpy(buf, "-- / --");
    if (strcmp(c.layer, buf)) { CACHE(layer, buf); set_text(ui_layer_val, buf); }

    if (printing && (s.have & BP_HAVE_PROGRESS)) {
        time_t eta = time(NULL) + s.mc_remaining_time * 60;
        struct tm tm;
        localtime_r(&eta, &tm);
        if (s.mc_remaining_time >= 60)
            snprintf(buf, sizeof buf, "预计 %02d:%02d 完成 · 剩余 %dh %02dm", tm.tm_hour, tm.tm_min,
                     s.mc_remaining_time / 60, s.mc_remaining_time % 60);
        else
            snprintf(buf, sizeof buf, "预计 %02d:%02d 完成 · 剩余 %dm", tm.tm_hour, tm.tm_min, s.mc_remaining_time);
    } else if (!strcmp(s.gcode_state, "FINISH")) {
        strcpy(buf, "打印完成");
    } else if (!strcmp(s.gcode_state, "FAILED")) {
        strcpy(buf, "打印失败");
    } else {
        strcpy(buf, "预计 --:-- 完成");
    }
    if (strcmp(c.eta, buf)) { CACHE(eta, buf); set_text(ui_eta, buf); }

    /* temperatures */
    if (s.have & BP_HAVE_TEMPS) {
        if (s.have & BP_HAVE_TARGETS) snprintf(buf, sizeof buf, "%d / %d" DEGREE "C", (int)(s.nozzle_temper + 0.5), s.nozzle_target);
        else snprintf(buf, sizeof buf, "%d" DEGREE "C", (int)(s.nozzle_temper + 0.5));
    } else strcpy(buf, "--");
    if (strcmp(c.noz, buf)) { CACHE(noz, buf); set_text(ui_noz_val, buf); }
    if (s.have & BP_HAVE_TEMPS) {
        if (s.have & BP_HAVE_TARGETS) snprintf(buf, sizeof buf, "%d / %d" DEGREE "C", (int)(s.bed_temper + 0.5), s.bed_target);
        else snprintf(buf, sizeof buf, "%d" DEGREE "C", (int)(s.bed_temper + 0.5));
    } else strcpy(buf, "--");
    if (strcmp(c.bed, buf)) { CACHE(bed, buf); set_text(ui_bed_val, buf); }

    /* AMS: one colour block per slot, the feeding slot gets a white frame */
    int shown = 0, act_unit = -1, act_tray = -1;
    for (int u = 0; u < s.ams_count && u < BP_MAX_AMS; u++) {
        if (s.ams[u].active && s.ams[u].tray_now >= 0) { act_unit = u; act_tray = s.ams[u].tray_now; }
        for (int k = 0; k < s.ams[u].tray_count && k < BP_TRAYS_PER_AMS; k++) {
            int i = shown++;
            if (i >= AMS_BLOCKS) break;
            uint32_t col = s.ams[u].tray[k].tray_color ? s.ams[u].tray[k].tray_color : 0x9AA7B4;
            int active = (u == act_unit && k == act_tray);
            lv_obj_clear_flag(ui_ams_blk[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_bg_color(ui_ams_blk[i], lv_color_hex(col), 0);
            lv_obj_set_style_bg_opa(ui_ams_blk[i], active ? LV_OPA_COVER : LV_OPA_50, 0);
            lv_obj_set_style_border_width(ui_ams_blk[i], active ? 2 : 0, 0);
            lv_obj_set_style_border_color(ui_ams_blk[i], lv_color_hex(C_TEXT), 0);
            lv_obj_set_style_border_opa(ui_ams_blk[i], LV_OPA_COVER, 0);
        }
    }
    for (int i = shown; i < c.ams_shown && i < AMS_BLOCKS; i++) lv_obj_add_flag(ui_ams_blk[i], LV_OBJ_FLAG_HIDDEN);
    c.ams_shown = shown;
    if (shown == 0) buf[0] = 0;
    else if (act_unit >= 0) {
        const bp_ams_t *u = &s.ams[act_unit];
        const char *type = act_tray < u->tray_count ? u->tray[act_tray].tray_type : "";
        snprintf(buf, sizeof buf, "AMS %d > 槽 %d   %s", u->id + 1, act_tray + 1, type);
    } else snprintf(buf, sizeof buf, "AMS: %d 个料仓", s.ams_count);
    if (strcmp(c.ams_info, buf)) {
        CACHE(ams_info, buf);
        set_text(ui_ams_info, buf);
        if (shown == 0) lv_obj_add_flag(ui_ams_info, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_clear_flag(ui_ams_info, LV_OBJ_FLAG_HIDDEN);
    }

    /* print speed gear + chamber/fan readout */
    if (s.have & BP_HAVE_SPEED) set_text(lv_obj_get_child(ui_speed_pill, 0), speed_text(s.speed_level));
    if (s.have & BP_HAVE_ENV) {
        snprintf(buf, sizeof buf, "舱温 %d" DEGREE "C · 散热风扇 %d%%",
                 (int)(s.chamber_temper + 0.5), s.cooling_fan);
        set_text(ui_env_lbl, buf);
    }

    /* control bar */
    set_text(lv_obj_get_child(ui_btn_pause, 0), state_is_paused(&s) ? LV_SYMBOL_PLAY " 继续" : LV_SYMBOL_PAUSE " 暂停");
    set_enabled(ui_btn_pause, printing);
    set_enabled(ui_btn_stop, printing);
}

/* ======================= WiFi page ======================= */
#define WIFI_ROWS 6

static lv_obj_t *w_dot, *w_ssid, *w_state, *w_ip, *w_list, *w_empty, *w_disc;

struct net_row {
    lv_obj_t *row, *ssid, *lock, *mark;
    lv_obj_t *bars[4];
    int bar_level;
    char path[152];
    int mapped;
};
static struct net_row g_rows[WIFI_ROWS];

static const wifi_net_t *active_net(void)
{
    int n = 0;
    const wifi_net_t *nets = wifi_nets(&n);
    for (int i = 0; i < n; i++)
        if (nets[i].connected) return &nets[i];
    return NULL;
}

static void on_wifi_back(lv_event_t *e) { (void)e; show_page(UI_PAGE_MAIN, -1); }

static void on_scan(lv_event_t *e)
{
    (void)e;
    wifi_scan();
    g_scan_until = lv_tick_get() + 5000;
}

static void on_disconnect(lv_event_t *e)
{
    (void)e;
    const wifi_net_t *act = active_net();
    if (act) {
        LOGI("wifi: disconnect %s", act->ssid);
        wifi_disconnect(act->path);
    }
}

static void open_pass_dialog(const char *path);

static void on_row_click(lv_event_t *e)
{
    struct net_row *r = lv_event_get_user_data(e);
    if (!r->path[0]) return;
    const wifi_net_t *net = wifi_find(r->path);
    if (!net || net->connected) return;
    LOGI("wifi: connecting to %s", net->ssid);
    bool bad_key = !strcmp(net->error, "invalid-key") || !strcmp(net->error, "auth-failed");
    if (net->sec == WIFI_SEC_OPEN || (net->favorite && !bad_key)) {
        wifi_connect(net->path, NULL);
    } else {
        open_pass_dialog(net->path);
    }
}

/* keyboard styling, lvmon's light theme */
static void style_keyboard(lv_obj_t *kb)
{
    lv_obj_set_style_bg_color(kb, lv_color_hex(C_CARD), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(kb, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(kb, 14, LV_PART_MAIN);
    lv_obj_set_style_border_width(kb, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(kb, lv_color_hex(C_CARD_BOR), LV_PART_MAIN);
    lv_obj_set_style_pad_all(kb, 5, LV_PART_MAIN);
    lv_obj_set_style_pad_row(kb, 4, LV_PART_MAIN);
    lv_obj_set_style_pad_column(kb, 4, LV_PART_MAIN);
    lv_obj_set_style_bg_color(kb, lv_color_hex(T->kb_key), LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(kb, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_radius(kb, 6, LV_PART_ITEMS);
    lv_obj_set_style_border_width(kb, 1, LV_PART_ITEMS);
    lv_obj_set_style_border_color(kb, lv_color_hex(T->kb_key_border), LV_PART_ITEMS);
    lv_obj_set_style_text_font(kb, F16, LV_PART_ITEMS);
    lv_obj_set_style_text_color(kb, lv_color_hex(C_TEXT), LV_PART_ITEMS);
}

static void on_pass_cancel(lv_event_t *e) { (void)e; modal_close(); }

static void on_pass_connect(lv_event_t *e)
{
    (void)e;
    const char *psk = lv_textarea_get_text(g_modal_ta);
    LOGI("wifi: sending passphrase for %s", g_modal_path);
    wifi_connect(g_modal_path, psk);
    modal_close();
}

static void open_pass_dialog(const char *path)
{
    snprintf(g_modal_path, sizeof g_modal_path, "%s", path);
    lv_obj_t *ov = modal_scrim();

    lv_obj_t *card = lv_obj_create(ov);
    lv_obj_set_pos(card, 14, 8);
    lv_obj_set_size(card, SCR_W - 28, 118);
    lv_obj_set_style_bg_color(card, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(C_CARD_BOR), 0);
    boxify(card);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *t = mk_label(card, F16, C_TEXT, "输入网络密码");
    lv_obj_set_pos(t, 16, 10);

    lv_obj_t *ta = lv_textarea_create(card);
    g_modal_ta = ta;
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_password_mode(ta, true);
    lv_textarea_set_max_length(ta, 64);
    lv_obj_set_pos(ta, 16, 40);
    lv_obj_set_size(ta, SCR_W - 170, 40);
    lv_obj_set_style_bg_color(ta, lv_color_hex(C_PILL), 0);
    lv_obj_set_style_border_width(ta, 1, 0);
    lv_obj_set_style_border_color(ta, lv_color_hex(C_CARD_BOR), 0);
    lv_obj_set_style_text_font(ta, F16, 0);
    lv_obj_set_style_text_color(ta, lv_color_hex(C_TEXT), 0);
    lv_obj_set_style_radius(ta, 10, 0);

    mk_pill(card, SCR_W - 140, 40, 112, 40, "连接", F16, C_ACCENT, C_ON_ACC, on_pass_connect, NULL);
    mk_pill(card, SCR_W - 140, 84, 112, 30, "取消", F14, C_PILL, C_TEXT, on_pass_cancel, NULL);

    lv_obj_t *kb = lv_keyboard_create(ov);
    g_modal_kb = kb;
    lv_obj_set_size(kb, SCR_W, SCR_H - 132);
    lv_obj_set_pos(kb, 0, 132);
    style_keyboard(kb);
    lv_keyboard_set_textarea(kb, ta);
}

/* signal bars + padlock rows, lvmon's design */
static void build_wifi(void)
{
    lv_obj_t *p = mk_page(UI_PAGE_WIFI);
    lv_obj_add_flag(p, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *back = lv_obj_create(p);
    lv_obj_set_pos(back, 0, 0);
    lv_obj_set_size(back, 48, TOP_H);
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(back, 0, 0);
    boxify(back);
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(mk_label(back, F20, C_TEXT, LV_SYMBOL_LEFT));
    mk_press_fx(back);
    lv_obj_add_event_cb(back, on_wifi_back, LV_EVENT_CLICKED, NULL);

    lv_obj_t *title = mk_label(p, F16, C_TEXT, "无线网络");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 10);

    /* left: connection status */
    lv_obj_t *lc = mk_card(p, 10, TOP_H + 4, 146, BODY_H, 16);
    lv_obj_t *icon = mk_label(lc, F28, C_LINE, LV_SYMBOL_WIFI);
    lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 10);
    w_dot = lv_obj_create(lc);
    lv_obj_set_pos(w_dot, 104, 16);
    lv_obj_set_size(w_dot, 12, 12);
    lv_obj_set_style_radius(w_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(w_dot, lv_color_hex(C_BAD), 0);
    lv_obj_set_style_bg_opa(w_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(w_dot, 0, 0);
    boxify(w_dot);
    w_ssid = mk_label(lc, F16, C_TEXT, "无线网络");
    lv_obj_set_width(w_ssid, 126);
    lv_label_set_long_mode(w_ssid, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(w_ssid, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(w_ssid, LV_ALIGN_TOP_MID, 0, 46);
    w_state = mk_label(lc, F14, C_DIM, "未连接");
    lv_obj_set_width(w_state, 130);
    lv_obj_set_style_text_align(w_state, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(w_state, LV_ALIGN_TOP_MID, 0, 70);
    w_ip = mk_label(lc, F14, C_TEXT, "");
    lv_obj_align(w_ip, LV_ALIGN_TOP_MID, 0, 92);
    w_disc = mk_pill(lc, 13, 118, 120, 30, "断开连接", F14, C_PILL, C_TEXT, on_disconnect, NULL);

    /* right: available networks */
    lv_obj_t *rc = mk_card(p, 162, TOP_H + 4, 308, BODY_H, 16);
    lv_obj_set_pos(mk_label(rc, F14, C_DIM, "可用网络"), 12, 8);
    mk_pill(rc, 226, 4, 68, 26, "扫描", F14, C_PILL, C_ACCENT, on_scan, NULL);

    w_list = lv_obj_create(rc);
    lv_obj_set_pos(w_list, 6, 32);
    lv_obj_set_size(w_list, 296, BODY_H - 40);
    lv_obj_set_style_bg_opa(w_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(w_list, 0, 0);
    boxify(w_list);
    lv_obj_add_flag(w_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(w_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(w_list, LV_SCROLLBAR_MODE_OFF);

    w_empty = mk_label(w_list, F14, C_DIM, "正在扫描…");
    lv_obj_set_pos(w_empty, 96, 70);

    for (int i = 0; i < WIFI_ROWS; i++) {
        struct net_row *r = &g_rows[i];
        memset(r, 0, sizeof *r);
        r->row = lv_obj_create(w_list);
        lv_obj_set_pos(r->row, 2, i * 33);
        lv_obj_set_size(r->row, 286, 30);
        lv_obj_set_style_radius(r->row, 14, 0);
        lv_obj_set_style_bg_opa(r->row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(r->row, 0, 0);
        boxify(r->row);
        lv_obj_add_flag(r->row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(r->row, LV_OBJ_FLAG_HIDDEN);
        mk_press_fx(r->row);
        lv_obj_add_event_cb(r->row, on_row_click, LV_EVENT_CLICKED, r);

        for (int b = 0; b < 4; b++) {
            lv_obj_t *bar = lv_obj_create(r->row);
            int bh = 4 + b * 3;
            lv_obj_set_pos(bar, 9 + b * 4, 21 - bh);
            lv_obj_set_size(bar, 3, bh);
            lv_obj_set_style_radius(bar, 1, 0);
            lv_obj_set_style_bg_color(bar, lv_color_hex(C_TRACK), 0);
            lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(bar, 0, 0);
            boxify(bar);
            r->bars[b] = bar;
        }

        r->ssid = mk_label(r->row, F16, C_TEXT, "");
        lv_obj_set_pos(r->ssid, 32, 4);
        lv_obj_set_width(r->ssid, 168);
        lv_label_set_long_mode(r->ssid, LV_LABEL_LONG_DOT);

        /* padlock: shackle + body */
        r->lock = lv_obj_create(r->row);
        lv_obj_set_pos(r->lock, 202, 7);
        lv_obj_set_size(r->lock, 14, 15);
        lv_obj_set_style_bg_opa(r->lock, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(r->lock, 0, 0);
        boxify(r->lock);
        lv_obj_t *shackle = lv_obj_create(r->lock);
        lv_obj_set_pos(shackle, 3, 0);
        lv_obj_set_size(shackle, 8, 9);
        lv_obj_set_style_radius(shackle, 4, 0);
        lv_obj_set_style_bg_opa(shackle, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(shackle, 2, 0);
        lv_obj_set_style_border_color(shackle, lv_color_hex(C_LINE), 0);
        boxify(shackle);
        lv_obj_t *body = lv_obj_create(r->lock);
        lv_obj_set_pos(body, 1, 6);
        lv_obj_set_size(body, 12, 9);
        lv_obj_set_style_radius(body, 2, 0);
        lv_obj_set_style_bg_color(body, lv_color_hex(C_LINE), 0);
        lv_obj_set_style_bg_opa(body, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(body, 0, 0);
        boxify(body);

        r->mark = mk_label(r->row, F14, C_ACCENT, "");
        lv_obj_set_pos(r->mark, 248, 6);
    }
}

static const char *wifi_state_text(const wifi_net_t *n)
{
    if (!n) return "未连接";
    if (n->connected) return n->ip[0] ? "已联网" : "已连接";
    if (!strcmp(n->state, "association") || !strcmp(n->state, "configuration")) return "连接中…";
    if (!strcmp(n->state, "failure")) {
        if (!strcmp(n->error, "invalid-key") || !strcmp(n->error, "auth-failed")) return "密码错误";
        if (!strcmp(n->error, "connect-failed")) return "连接失败";
    }
    return "未连接";
}

static void update_wifi_page(void)
{
    int n = 0;
    const wifi_net_t *nets = wifi_nets(&n);
    const wifi_net_t *act = active_net();
    bool busy = false;
    for (int i = 0; i < n; i++)
        if (!strcmp(nets[i].state, "association") || !strcmp(nets[i].state, "configuration")) busy = true;

    set_text(w_ssid, act ? act->ssid : "无线网络");
    set_text(w_state, busy ? "连接中…" : wifi_state_text(act));
    set_text(w_ip, act && act->ip[0] ? act->ip : "");
    lv_obj_set_style_text_color(w_state, lv_color_hex(act ? C_TEXT : (busy ? C_WARN : C_DIM)), 0);
    lv_obj_set_style_bg_color(w_dot, lv_color_hex(act ? C_OK : (busy ? C_WARN : C_BAD)), 0);
    lv_obj_set_style_bg_color(w_disc, lv_color_hex(act ? C_PILL : C_TRACK), 0);
    lv_obj_set_style_text_color(lv_obj_get_child(w_disc, 0), lv_color_hex(act ? C_TEXT : C_DIM), 0);

    /* also keep the main page wifi chip in sync */
    set_text(m_wifi_txt, act ? act->ssid : (busy ? "连接中…" : "无线网络"));
    lv_obj_set_style_bg_color(m_wifi_dot, lv_color_hex(act ? C_OK : (busy ? C_WARN : C_BAD)), 0);

    int shown = 0;
    for (int i = 0; i < WIFI_ROWS; i++) {
        struct net_row *r = &g_rows[i];
        if (i < n) {
            const wifi_net_t *net = &nets[i];
            lv_obj_clear_flag(r->row, LV_OBJ_FLAG_HIDDEN);
            set_text(r->ssid, net->ssid);
        if (net->sec == WIFI_SEC_OPEN) lv_obj_add_flag(r->lock, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_clear_flag(r->lock, LV_OBJ_FLAG_HIDDEN);
            set_text(r->mark, net->connected ? LV_SYMBOL_OK : (net->favorite ? LV_SYMBOL_SAVE : ""));
            bool sel = net->connected;
            lv_obj_set_style_bg_opa(r->row, sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
            lv_obj_set_style_bg_color(r->row, lv_color_hex(C_ROWSEL), 0);
            lv_obj_set_style_text_color(r->ssid, lv_color_hex(sel ? C_ACCENT : C_TEXT), 0);
            int lvl = (net->strength >= 75) ? 4 : (net->strength >= 50) ? 3 : (net->strength >= 25) ? 2 : 1;
            if (r->bar_level != lvl) {
                r->bar_level = lvl;
                for (int b = 0; b < 4; b++)
                    lv_obj_set_style_bg_color(r->bars[b], lv_color_hex(b < lvl ? C_LINE : C_TRACK), 0);
            }
            if (!r->mapped || strcmp(r->path, net->path)) {
                snprintf(r->path, sizeof r->path, "%s", net->path);
                r->mapped = 1;
            }
            shown++;
        } else {
            lv_obj_add_flag(r->row, LV_OBJ_FLAG_HIDDEN);
            r->path[0] = 0;
            r->mapped = 0;
        }
    }
    if (shown == 0) lv_obj_clear_flag(w_empty, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(w_empty, LV_OBJ_FLAG_HIDDEN);
    bool scanning = (int32_t)(g_scan_until - lv_tick_get()) > 0;
    if (shown == 0)
        set_text(w_empty, scanning ? "正在扫描…" : "未找到网络");
}

/* ======================= main page build ======================= */
static void on_open_wifi(lv_event_t *e)
{
    (void)e;
    wifi_scan();
    g_scan_until = lv_tick_get() + 5000;
    show_page(UI_PAGE_WIFI, 1);
}

static void style_btn(lv_obj_t *b, uint32_t fg)
{
    lv_obj_set_style_bg_color(b, lv_color_hex(C_PILL), 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(C_TRACK), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(b, LV_OPA_40, LV_STATE_DISABLED);
    lv_obj_set_style_text_opa(b, LV_OPA_50, LV_STATE_DISABLED);
    lv_obj_set_style_text_font(b, F16, 0);
    lv_obj_set_style_text_color(b, lv_color_hex(fg), 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_border_color(b, lv_color_hex(C_CARD_BOR), 0);
}

static void build_main(void)
{
    lv_obj_t *p = mk_page(UI_PAGE_MAIN);

    /* --- top bar --- */
    lv_obj_t *bar = mk_card(p, 0, 0, SCR_W, TOP_H, 0);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_set_style_shadow_width(bar, 0, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(bar, 1, 0);
    ui_badge = lv_obj_create(bar);
    lv_obj_set_pos(ui_badge, 8, 7);
    lv_obj_set_size(ui_badge, 86, 22);
    lv_obj_set_style_radius(ui_badge, 11, 0);
    lv_obj_set_style_bg_color(ui_badge, lv_color_hex(C_DIM), 0);
    lv_obj_set_style_bg_opa(ui_badge, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ui_badge, 0, 0);
    boxify(ui_badge);
    ui_badge_lbl = mk_label(ui_badge, F14, C_ON_ACC, "IDLE");
    lv_obj_center(ui_badge_lbl);
    ui_file_lbl = mk_label(bar, F16, C_TEXT, "暂无打印任务");
    lv_obj_set_pos(ui_file_lbl, 118, 8);
    lv_obj_set_width(ui_file_lbl, 238);
    lv_label_set_long_mode(ui_file_lbl, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_anim_speed(ui_file_lbl, 24, 0);
    ui_led = lv_obj_create(bar);
    lv_obj_set_pos(ui_led, 100, 13);
    lv_obj_set_size(ui_led, 10, 10);
    lv_obj_set_style_radius(ui_led, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(ui_led, lv_color_hex(C_BAD), 0);
    lv_obj_set_style_bg_opa(ui_led, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ui_led, 0, 0);
    boxify(ui_led);

    /* wifi chip (opens the wifi page) */
    m_wifi_chip = lv_obj_create(bar);
    lv_obj_set_pos(m_wifi_chip, 360, 4);
    lv_obj_set_size(m_wifi_chip, 52, TOP_H - 8);
    lv_obj_set_style_radius(m_wifi_chip, 14, 0);
    lv_obj_set_style_bg_color(m_wifi_chip, lv_color_hex(C_PILL), 0);
    lv_obj_set_style_bg_opa(m_wifi_chip, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(m_wifi_chip, 1, 0);
    lv_obj_set_style_border_color(m_wifi_chip, lv_color_hex(C_CARD_BOR), 0);
    boxify(m_wifi_chip);
    lv_obj_add_flag(m_wifi_chip, LV_OBJ_FLAG_CLICKABLE);
    mk_press_fx(m_wifi_chip);
    lv_obj_add_event_cb(m_wifi_chip, on_open_wifi, LV_EVENT_CLICKED, NULL);
    lv_obj_t *wicon = mk_label(m_wifi_chip, F16, C_LINE, LV_SYMBOL_WIFI);
    lv_obj_set_pos(wicon, 5, 5);
    m_wifi_dot = lv_obj_create(m_wifi_chip);
    lv_obj_set_pos(m_wifi_dot, 34, 9);
    lv_obj_set_size(m_wifi_dot, 10, 10);
    lv_obj_set_style_radius(m_wifi_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(m_wifi_dot, lv_color_hex(C_BAD), 0);
    lv_obj_set_style_bg_opa(m_wifi_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(m_wifi_dot, 0, 0);
    boxify(m_wifi_dot);
    m_wifi_txt = mk_label(m_wifi_chip, F14, C_TEXT, "");
    lv_obj_set_pos(m_wifi_txt, -1000, -1000);   /* dot-only chip; the ssid shows on the wifi page */

    /* lamp toggle inside the top bar (44x44 hit area overlapping the bar edge) */
    lv_obj_t *lamp = lv_obj_create(p);
    lv_obj_set_pos(lamp, SCR_W - 58, 0);
    lv_obj_set_size(lamp, 44, TOP_H);
    lv_obj_set_style_bg_opa(lamp, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(lamp, 0, 0);
    boxify(lamp);
    lv_obj_add_flag(lamp, LV_OBJ_FLAG_CLICKABLE);
    mk_press_fx(lamp);
    lv_obj_add_event_cb(lamp, on_lamp_cb, LV_EVENT_CLICKED, NULL);
    ui_lamp_pill = lv_obj_create(lamp);
    lv_obj_set_pos(ui_lamp_pill, 4, 10);
    lv_obj_set_size(ui_lamp_pill, 36, 20);
    lv_obj_set_style_radius(ui_lamp_pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(ui_lamp_pill, lv_color_hex(C_TRACK), 0);
    lv_obj_set_style_bg_opa(ui_lamp_pill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ui_lamp_pill, 1, 0);
    lv_obj_set_style_border_color(ui_lamp_pill, lv_color_hex(C_CARD_BOR), 0);
    boxify(ui_lamp_pill);
    ui_lamp_knob = lv_obj_create(ui_lamp_pill);
    lv_obj_set_pos(ui_lamp_knob, 2, 2);
    lv_obj_set_size(ui_lamp_knob, 16, 16);
    lv_obj_set_style_radius(ui_lamp_knob, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(ui_lamp_knob, lv_color_hex(C_ON_ACC), 0);
    lv_obj_set_style_bg_opa(ui_lamp_knob, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ui_lamp_knob, 0, 0);
    boxify(ui_lamp_knob);

    /* --- left: thumbnail card --- */
    lv_obj_t *left = mk_card(p, 8, BODY_TOP, 214, BODY_H, 16);
    ui_img = lv_img_create(left);
    lv_obj_add_flag(ui_img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_align(ui_img, LV_ALIGN_CENTER, 0, 0);
    ui_placeholder = mk_label(left, F14, C_DIM, "暂无打印任务");
    lv_obj_center(ui_placeholder);

    /* --- right: job data (directly on the gradient background) --- */
    ui_pct = mk_label(p, F44, C_TEXT, "--");
    lv_obj_set_pos(ui_pct, 232, BODY_TOP - 4);
    lv_obj_t *lt = mk_label(p, F14, C_DIM, "层数");
    lv_obj_set_pos(lt, 366, BODY_TOP + 2);
    ui_layer_val = mk_label(p, F20, C_TEXT, "-- / --");
    lv_obj_set_pos(ui_layer_val, 366, BODY_TOP + 20);
    ui_bar = lv_bar_create(p);
    lv_obj_set_pos(ui_bar, 232, BODY_TOP + 64);
    lv_obj_set_size(ui_bar, 240, 10);
    lv_bar_set_range(ui_bar, 0, 100);
    lv_bar_set_value(ui_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(ui_bar, lv_color_hex(C_TRACK), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(ui_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(ui_bar, 5, LV_PART_MAIN);
    lv_obj_set_style_border_width(ui_bar, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(ui_bar, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(ui_bar, 5, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(ui_bar, lv_color_hex(C_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(ui_bar, LV_OPA_COVER, LV_PART_INDICATOR);
    ui_eta = mk_label(p, F16, C_TEXT, "预计 --:-- 完成");
    lv_obj_set_pos(ui_eta, 232, BODY_TOP + 80);
    lv_obj_t *nt = mk_label(p, F14, C_DIM, "喷头");
    lv_obj_set_pos(nt, 232, BODY_TOP + 106);
    ui_noz_val = mk_label(p, F16, C_TEXT, "--");
    lv_obj_set_pos(ui_noz_val, 232, BODY_TOP + 124);
    lv_obj_t *bt = mk_label(p, F14, C_DIM, "热床");
    lv_obj_set_pos(bt, 360, BODY_TOP + 106);
    ui_bed_val = mk_label(p, F16, C_TEXT, "--");
    lv_obj_set_pos(ui_bed_val, 360, BODY_TOP + 124);
    for (int i = 0; i < AMS_BLOCKS; i++) {
        ui_ams_blk[i] = lv_obj_create(p);
        lv_obj_set_pos(ui_ams_blk[i], 232 + i * 25, BODY_TOP + 140);
        lv_obj_set_size(ui_ams_blk[i], 21, 21);
        lv_obj_set_style_radius(ui_ams_blk[i], 6, 0);
        lv_obj_set_style_bg_color(ui_ams_blk[i], lv_color_hex(0x9AA7B4), 0);
        lv_obj_set_style_bg_opa(ui_ams_blk[i], LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(ui_ams_blk[i], 0, 0);
        boxify(ui_ams_blk[i]);
        lv_obj_add_flag(ui_ams_blk[i], LV_OBJ_FLAG_HIDDEN);
    }
    ui_ams_info = mk_label(p, F14, C_DIM, "");
    lv_obj_set_pos(ui_ams_info, 364, BODY_TOP + 142);
    lv_obj_add_flag(ui_ams_info, LV_OBJ_FLAG_HIDDEN);

    /* print speed gear + chamber environment (borrowed from PrintDeck) */
    ui_speed_pill = mk_pill(p, 232, BODY_TOP + 164, 86, 22, "速度", F14, C_PILL, C_TEXT, on_speed_cb, NULL);
    ui_env_lbl = mk_label(p, F14, C_DIM, "");
    lv_obj_set_pos(ui_env_lbl, 328, BODY_TOP + 166);

    /* --- bottom: three pills --- */
    lv_obj_t *pb = mk_pill(p, 8, SCR_H - BOTTOM_H, 152, BOTTOM_H, LV_SYMBOL_PAUSE " 暂停", F16, C_PILL, C_TEXT, on_pause_cb, NULL);
    ui_btn_pause = pb;
    style_btn(ui_btn_pause, C_TEXT);
    lv_obj_t *sb = mk_pill(p, 164, SCR_H - BOTTOM_H, 152, BOTTOM_H, LV_SYMBOL_STOP " 停止", F16, C_PILL, C_BAD, on_stop_cb, NULL);
    ui_btn_stop = sb;
    style_btn(ui_btn_stop, C_BAD);
    lv_obj_t *db = mk_pill(p, 320, SCR_H - BOTTOM_H, 152, BOTTOM_H, LV_SYMBOL_LIST " 详情", F16, C_PILL, C_TEXT, on_details_cb, NULL);
    style_btn(db, C_TEXT);
    set_enabled(ui_btn_pause, 0);
    set_enabled(ui_btn_stop, 0);
}

/* ======================= tick ======================= */
static int g_tick;

static void on_tick(lv_timer_t *t)
{
    (void)t;
    wifi_pump();
    int on_wifi = g_cur_page == UI_PAGE_WIFI;
    bool scanning = (int32_t)(g_scan_until - lv_tick_get()) > 0;
    if (on_wifi || scanning) {
        wifi_refresh();
        update_wifi_page();
    } else if ((g_tick % 10) == 0) {
        wifi_refresh();            /* keep the chip indicator fresh */
        update_wifi_page();
    }
    refresh_cb(NULL);
    g_tick++;
}

/* ======================= lifecycle ======================= */
int ui_init(const bp_config *cfg, int headless)
{
    lv_init();
    if (fb_open(&s_fb, headless ? "headless" : cfg->fb_device) != 0) return -1;

    lv_disp_draw_buf_init(&s_draw_buf, s_buf1, s_buf2, SCR_W * DRAW_BUF_LINES);
    lv_disp_drv_init(&s_disp_drv);
    s_disp_drv.hor_res = s_fb.w;
    s_disp_drv.ver_res = s_fb.h;
    s_disp_drv.flush_cb = fb_flush;
    s_disp_drv.draw_buf = &s_draw_buf;
    s_disp_drv.user_data = &s_fb;
    lv_disp_drv_register(&s_disp_drv);

    s_touch.swap = cfg->swap_xy;
    s_touch.inv_x = cfg->invert_x;
    s_touch.inv_y = cfg->invert_y;
    evdev_open(&s_touch, cfg->evdev_device);     /* failure just leaves touch disabled */
    lv_indev_drv_init(&s_indev_drv);
    s_indev_drv.type = LV_INDEV_TYPE_POINTER;
    s_indev_drv.read_cb = indev_read_cb;
    s_indev_drv.user_data = &s_touch;
    lv_indev_drv_register(&s_indev_drv);

    /* CJK text through FreeType; Montserrat stays as the LV_SYMBOL fallback. */
    static const int fsize[] = { 14, 16, 20, 28, 44 };
    static lv_ft_info_t finfo[5];
    lv_font_t **fslot[5] = { &s_f14, &s_f16, &s_f20, &s_f28, &s_f44 };
    int ffail = 0;
    for (int i = 0; i < 5; i++) {
        lv_ft_info_t *info = &finfo[i];
        memset(info, 0, sizeof *info);
        info->name = FONT_PATH;
        info->weight = (uint16_t)fsize[i];
        info->style = FT_FONT_STYLE_NORMAL;
        if (!lv_ft_font_init(info)) {
            LOGE("font: FreeType init failed for %d px", fsize[i]);
            ffail = 1;
            *fslot[i] = (lv_font_t *)&lv_font_montserrat_14;
        } else {
            *fslot[i] = info->font;
        }
    }
    if (ffail) LOGE("font: falling back to Montserrat where init failed");
    if (s_f14) s_f14->fallback = &lv_font_montserrat_14;
    if (s_f16) s_f16->fallback = &lv_font_montserrat_16;
    if (s_f20) s_f20->fallback = &lv_font_montserrat_20;
    if (s_f28) s_f28->fallback = &lv_font_montserrat_28;

    g_root = lv_obj_create(NULL);
    lv_scr_load(g_root);
    lv_obj_set_style_bg_color(g_root, lv_color_hex(C_BG_TOP), 0);
    lv_obj_set_style_bg_grad_color(g_root, lv_color_hex(C_BG_BOT), 0);
    lv_obj_set_style_bg_grad_dir(g_root, LV_GRAD_DIR_VER, 0);
    boxify(g_root);

    build_main();
    build_wifi();
    refresh_cb(NULL);
    lv_timer_create(on_tick, 1000, NULL);
    wifi_init();
    wifi_refresh();
    update_wifi_page();
    return 0;
}

void ui_run(void)
{
    while (g_running) {
        uint32_t next = lv_timer_handler();     /* LVGL work: refresh, input, timers */
        if (next > 20 || next == LV_NO_TIMER_READY) next = 20;
        usleep(next * 1000);
    }
}

void ui_shutdown(const char *screenshot_ppm)
{
    console_release();
    if (!screenshot_ppm || !s_fb.headless || !s_fb.mem) return;
    FILE *f = fopen(screenshot_ppm, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", s_fb.w, s_fb.h);
    for (int i = 0; i < s_fb.w * s_fb.h; i++) {
        uint16_t px = (uint16_t)(s_fb.mem[i * 2] | (s_fb.mem[i * 2 + 1] << 8));
        uint8_t rgb[3] = { (uint8_t)(((px >> 11) & 31) << 3), (uint8_t)(((px >> 5) & 63) << 2), (uint8_t)((px & 31) << 3) };
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
    LOGI("wrote screenshot %s", screenshot_ppm);
}
