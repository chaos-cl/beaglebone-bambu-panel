/* bambu-panel: shared state, incremental report merging (cJSON) and INI config. */
#include "state.h"
#include "ticks.h"

#include <cjson/cJSON.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bp_state g_state;
pthread_mutex_t g_state_mtx = PTHREAD_MUTEX_INITIALIZER;
volatile sig_atomic_t g_running = 1;

static void copy_str(char *dst, size_t n, const char *src)
{
    if (!src || n == 0) return;
    size_t l = strlen(src);
    if (l >= n) l = n - 1;
    memcpy(dst, src, l);
    dst[l] = 0;
}

void state_init(bp_state *st)
{
    memset(st, 0, sizeof *st);
    for (int i = 0; i < BP_MAX_AMS; i++) st->ams[i].tray_now = -1;
    strcpy(st->gcode_state, "IDLE");
}

void state_config_defaults(bp_config *cfg)
{
    memset(cfg, 0, sizeof *cfg);
    strcpy(cfg->fb_device, "/dev/fb0");
    strcpy(cfg->evdev_device, "auto");
    cfg->mqtt_port = 8883;
    cfg->ftp_port = 990;
}

/* ---- cJSON helpers: return 1 only when the key exists with a usable value ---- */
static int j_int(const cJSON *o, const char *key, long *out)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (!v || cJSON_IsNull(v)) return 0;
    int type = v->type & 0xFF;
    if (type == cJSON_Number) *out = (long)v->valuedouble;
    else if (type == cJSON_String) *out = strtol(v->valuestring, NULL, 10);
    else if (type == cJSON_True) *out = 1;
    else if (type == cJSON_False) *out = 0;
    else return 0;
    return 1;
}

static int j_dbl(const cJSON *o, const char *key, double *out)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (!v || cJSON_IsNull(v)) return 0;
    int type = v->type & 0xFF;
    if (type == cJSON_Number) *out = v->valuedouble;
    else if (type == cJSON_String) *out = strtod(v->valuestring, NULL);
    else return 0;
    return 1;
}

static int j_str(const cJSON *o, const char *key, char *dst, size_t n)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (!v || (v->type & 0xFF) != cJSON_String || !v->valuestring) return 0;
    copy_str(dst, n, v->valuestring);
    return 1;
}

/* "#RRGGBBAA", "#RRGGBB" or "RRGGBB" -> 0xRRGGBB */
static uint32_t parse_rgb(const char *s)
{
    if (!s) return 0;
    if (*s == '#') s++;
    unsigned v = 0;
    if (sscanf(s, "%6x", &v) != 1) return 0;
    return v;
}

static void apply_print(bp_state *st, const cJSON *print)
{
    long i;

    if (j_str(print, "gcode_state", st->gcode_state, sizeof st->gcode_state)) st->have |= BP_HAVE_STATE;
    if (j_str(print, "gcode_file", st->gcode_file, sizeof st->gcode_file)) st->have |= BP_HAVE_FILE;

    if (j_dbl(print, "nozzle_temper", &st->nozzle_temper)) st->have |= BP_HAVE_TEMPS;
    if (j_dbl(print, "bed_temper", &st->bed_temper)) st->have |= BP_HAVE_TEMPS;
    if (j_int(print, "nozzle_target_temper", &i)) { st->nozzle_target = (int)i; st->have |= BP_HAVE_TARGETS; }
    if (j_int(print, "bed_target_temper", &i)) { st->bed_target = (int)i; st->have |= BP_HAVE_TARGETS; }

    if (j_int(print, "mc_percent", &i)) { st->mc_percent = (int)i; st->have |= BP_HAVE_PROGRESS; }
    if (j_int(print, "mc_remaining_time", &i)) { st->mc_remaining_time = (int)i; st->have |= BP_HAVE_PROGRESS; }
    if (j_int(print, "layer_num", &i)) { st->layer_num = (int)i; st->have |= BP_HAVE_LAYERS; }
    if (j_int(print, "total_layer_num", &i)) { st->total_layer_num = (int)i; st->have |= BP_HAVE_LAYERS; }

    if (j_int(print, "print_error", &i)) { st->print_error = (int)i; }

    /* print speed gear: 1 = silent, 2 = standard, 3 = sport */
    if (j_int(print, "spd_lvl", &i)) { st->speed_level = (int)i; st->have |= BP_HAVE_SPEED; }
    /* chamber temperature + part cooling / heatbreak fan percentages */
    if (j_dbl(print, "chamber_temper", &st->chamber_temper)) st->have |= BP_HAVE_ENV;
    if (j_int(print, "cooling_fan_speed", &i)) { st->cooling_fan = (int)i; st->have |= BP_HAVE_ENV; }
    if (j_int(print, "heatbreak_fan_speed", &i)) { st->heatbreak_fan = (int)i; st->have |= BP_HAVE_ENV; }

    /* lights_report: [{"node":"chamber_light","mode":"on"}] — prefer chamber_light, else last entry */
    const cJSON *lights = cJSON_GetObjectItemCaseSensitive(print, "lights_report");
    if (cJSON_IsArray(lights)) {
        const cJSON *e, *last = NULL;
        cJSON_ArrayForEach(e, lights) {
            const cJSON *node = cJSON_GetObjectItemCaseSensitive(e, "node");
            const cJSON *mode = cJSON_GetObjectItemCaseSensitive(e, "mode");
            if (!mode || (mode->type & 0xFF) != cJSON_String) continue;
            last = mode;
            if (node && node->valuestring && !strcmp(node->valuestring, "chamber_light")) break;
        }
        if (last) {
            st->lights_on = !strcmp(last->valuestring, "on");
            st->have |= BP_HAVE_LIGHTS;
        }
    }

    /* msg: active HMS alarms; an empty array clears them */
    const cJSON *msg = cJSON_GetObjectItemCaseSensitive(print, "msg");
    if (cJSON_IsArray(msg)) {
        int n = 0;
        const cJSON *m;
        cJSON_ArrayForEach(m, msg) {
            if (!cJSON_IsObject(m) || n >= BP_MAX_HMS) continue;
            long module = 0, num = 0;
            j_int(m, "module", &module);
            j_int(m, "num", &num);
            if (!j_str(m, "code", st->hms[n], sizeof st->hms[n]))
                snprintf(st->hms[n], sizeof st->hms[n], "%02lX00-%04lX", module & 0xFF, num & 0xFFFF);
            n++;
        }
        st->hms_count = n;
        st->have |= BP_HAVE_HMS;
    }
}

static void apply_ams(bp_state *st, const cJSON *ams)
{
    const cJSON *units = cJSON_GetObjectItemCaseSensitive(ams, "ams");
    if (!units) return;                       /* key absent: keep what we have */
    st->have |= BP_HAVE_AMS;
    if (!cJSON_IsArray(units)) {              /* explicit null: no AMS attached */
        st->ams_count = 0;
        return;
    }

    int n = 0, idx = 0;
    long v;
    const cJSON *u;
    cJSON_ArrayForEach(u, units) {
        int id = idx++;
        if (!cJSON_IsObject(u)) continue;     /* absent units are reported as null */
        if (j_int(u, "id", &v)) id = (int)v;
        if (n >= BP_MAX_AMS) break;
        bp_ams_t *unit = &st->ams[n++];
        memset(unit, 0, sizeof *unit);
        unit->id = id;
        unit->tray_now = -1;
        if (j_int(u, "tray_now", &v)) unit->tray_now = (int)v;

        const cJSON *trays = cJSON_GetObjectItemCaseSensitive(u, "tray");
        int t = 0;
        const cJSON *tr;
        cJSON_ArrayForEach(tr, trays) {
            if (!cJSON_IsObject(tr) || t >= BP_TRAYS_PER_AMS) continue;
            char type[32] = "", color[16] = "";
            if (j_str(tr, "tray_type", type, sizeof type) && type[0]) {
                copy_str(unit->tray[t].tray_type, sizeof unit->tray[t].tray_type, type);
                if (j_str(tr, "tray_color", color, sizeof color)) unit->tray[t].tray_color = parse_rgb(color);
                t++;
            }
        }
        unit->tray_count = t;
    }
    st->ams_count = n;

    /* tray_now_bits: one hex byte per AMS unit id, bit i of byte b -> unit (b*8+i) is in use */
    int any = 0;
    const cJSON *bits = cJSON_GetObjectItemCaseSensitive(ams, "tray_now_bits");
    if (bits && (bits->type & 0xFF) == cJSON_String && bits->valuestring) {
        size_t len = strlen(bits->valuestring);
        for (int i = 0; i < n; i++) {
            size_t p = (size_t)(st->ams[i].id / 8) * 2;
            if (p + 1 < len) {
                char b[3] = { bits->valuestring[p], bits->valuestring[p + 1], 0 };
                st->ams[i].active = (strtol(b, NULL, 16) >> (st->ams[i].id % 8)) & 1;
                any |= st->ams[i].active;
            }
        }
    }
    if (!any) {                               /* no bits reported: use the first loaded unit */
        for (int i = 0; i < n; i++) {
            if (st->ams[i].tray_now >= 0) { st->ams[i].active = 1; break; }
        }
    }
}

void state_apply_report(bp_state *st, const char *json)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) return;
    st->last_report_ms = bp_tick_ms();

    const cJSON *print = cJSON_GetObjectItemCaseSensitive(root, "print");
    if (cJSON_IsObject(print)) apply_print(st, print);

    const cJSON *ams = cJSON_GetObjectItemCaseSensitive(root, "ams");
    if (cJSON_IsObject(ams)) apply_ams(st, ams);

    const cJSON *info = cJSON_GetObjectItemCaseSensitive(root, "info");
    const cJSON *mods = cJSON_GetObjectItemCaseSensitive(info, "module");
    const cJSON *m;
    cJSON_ArrayForEach(m, mods) {
        char name[32] = "";
        if (j_str(m, "name", name, sizeof name) && !strcmp(name, "ota")) {
            if (j_str(m, "sw_ver", st->firmware, sizeof st->firmware)) st->have |= BP_HAVE_FW;
        }
    }
    cJSON_Delete(root);
}

int state_is_printing(const bp_state *st)
{
    return !strcmp(st->gcode_state, "RUNNING");
}

int state_is_paused(const bp_state *st)
{
    return !strcmp(st->gcode_state, "PAUSE");
}

/* ---- minimal INI reader: `key = value`, '#' or ';' comments, [sections] ignored ---- */
static char *trim(char *s)
{
    while (isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    return s;
}

int state_config_load(bp_config *cfg, const char *path, char *err, int errsz)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        snprintf(err, errsz, "cannot open %s", path);
        return -1;
    }
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char *s = trim(line);
        if (*s == 0 || *s == '#' || *s == ';' || *s == '[') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = trim(s), *v = trim(eq + 1);
        if      (!strcmp(k, "printer_ip"))    copy_str(cfg->printer_ip, sizeof cfg->printer_ip, v);
        else if (!strcmp(k, "printer_sn"))    copy_str(cfg->printer_sn, sizeof cfg->printer_sn, v);
        else if (!strcmp(k, "access_code"))   copy_str(cfg->access_code, sizeof cfg->access_code, v);
        else if (!strcmp(k, "fb_device"))     copy_str(cfg->fb_device, sizeof cfg->fb_device, v);
        else if (!strcmp(k, "evdev_device"))  copy_str(cfg->evdev_device, sizeof cfg->evdev_device, v);
        else if (!strcmp(k, "thumb_url"))     copy_str(cfg->thumb_url, sizeof cfg->thumb_url, v);
        else if (!strcmp(k, "swap_xy"))       cfg->swap_xy = atoi(v);
        else if (!strcmp(k, "invert_x"))      cfg->invert_x = atoi(v);
        else if (!strcmp(k, "invert_y"))      cfg->invert_y = atoi(v);
        else if (!strcmp(k, "mqtt_port"))     cfg->mqtt_port = atoi(v);
        else if (!strcmp(k, "ftp_port"))      cfg->ftp_port = atoi(v);
    }
    fclose(f);
    return 0;
}
