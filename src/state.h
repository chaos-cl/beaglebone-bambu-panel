#ifndef STATE_H
#define STATE_H
/* bambu-panel: shared printer state, configuration and incremental-report merging.
 *
 * Threading rule: the MQTT worker and the mock thread only *write* g_state under
 * g_state_mtx; the LVGL main thread only *reads* snapshots under the same mutex.
 * No LVGL call ever happens while the mutex is held, and no network I/O happens
 * on the LVGL thread. */
#include <pthread.h>
#include <signal.h>
#include <stdint.h>

#define BP_MAX_AMS        4
#define BP_TRAYS_PER_AMS 4
#define BP_MAX_HMS        4

/* bit flags for fields that have been reported at least once */
#define BP_HAVE_STATE    (1u << 0)
#define BP_HAVE_FILE     (1u << 1)
#define BP_HAVE_TEMPS    (1u << 2)
#define BP_HAVE_TARGETS  (1u << 3)
#define BP_HAVE_PROGRESS (1u << 4)
#define BP_HAVE_LAYERS   (1u << 5)
#define BP_HAVE_LIGHTS   (1u << 6)
#define BP_HAVE_AMS      (1u << 7)
#define BP_HAVE_HMS      (1u << 8)
#define BP_HAVE_FW       (1u << 9)
#define BP_HAVE_SPEED    (1u << 10)
#define BP_HAVE_ENV      (1u << 11)

typedef struct {
    char     tray_type[16];   /* "PLA", "PETG", ... empty = slot not loaded */
    uint32_t tray_color;      /* 0xRRGGBB from "#RRGGBBAA" */
} bp_tray_t;

typedef struct {
    int      id;              /* AMS unit id as reported */
    int      tray_now;        /* active tray index in this unit, -1 = none */
    int      active;          /* this unit feeds the current job (tray_now_bits) */
    int      tray_count;
    bp_tray_t tray[BP_TRAYS_PER_AMS];
} bp_ams_t;

typedef struct {
    /* print.* — every field keeps its last reported value (reports are incremental) */
    char     gcode_state[24]; /* IDLE / RUNNING / PAUSE / FINISH / FAILED ... */
    char     gcode_file[256];
    double   nozzle_temper, bed_temper;
    int      nozzle_target, bed_target;
    int      mc_percent, mc_remaining_time;       /* remaining time in minutes */
    int      layer_num, total_layer_num;
    int      lights_on;
    int      print_error;
    int      speed_level;                         /* print.speed.spd_lvl: 1 silent / 2 standard / 3 sport */
    double   chamber_temper;                      /* print.chamber_temper */
    int      cooling_fan;                         /* print.cooling_fan_speed, percent */
    int      heatbreak_fan;                       /* print.heatbreak_fan_speed, percent */
    int      hms_count;                           /* active HMS alarms (print.msg[]) */
    char     hms[BP_MAX_HMS][20];
    char     firmware[24];                        /* info.module[name=ota].sw_ver */
    uint32_t have;                               /* BP_HAVE_* */

    /* ams.* */
    int      ams_count;
    bp_ams_t ams[BP_MAX_AMS];

    /* connection (set by the MQTT worker) */
    int      mqtt_connected;
    uint32_t last_report_ms;     /* tick of the last accepted report (watchdog) */

    /* thumbnail handoff: worker allocates an RGB565A8 image, UI takes and frees it.
     * thumb_clear = 1 tells the UI to drop whatever thumbnail it shows (job without
     * a plate picture, or a download that failed) and show the placeholder. */
    uint8_t *thumb_pending;
    int      thumb_clear;
    int      thumb_w, thumb_h;
} bp_state;

typedef struct {
    char printer_ip[64];
    char printer_sn[64];
    char access_code[32];
    char fb_device[64];       /* default /dev/fb0 */
    char evdev_device[64];    /* "auto" or /dev/input/eventN */
    int  swap_xy, invert_x, invert_y;   /* touch calibration */
    int  mqtt_port;           /* default 8883 */
    int  ftp_port;            /* default 990 */
    char thumb_url[256];      /* optional: override the .3mf download URL (testing) */
} bp_config;

extern bp_state g_state;
extern pthread_mutex_t g_state_mtx;
extern volatile sig_atomic_t g_running;

void state_init(bp_state *st);
void state_config_defaults(bp_config *cfg);
/* Merge one incremental `device/<sn>/report` JSON document into st (caller holds the mutex).
 * Only keys present in the document are written; absent keys leave st untouched. */
void state_apply_report(bp_state *st, const char *json);
int  state_is_printing(const bp_state *st);
int  state_is_paused(const bp_state *st);
/* Minimal `key = value` INI reader; unknown keys and [sections] are ignored. */
int  state_config_load(bp_config *cfg, const char *path, char *err, int errsz);

#endif /* STATE_H */
