/* bambu-panel — Bambu Lab A1 mini monitor/control panel (LVGL on fbdev + evdev).
 *
 * Threads:
 *   main      LVGL only (lv_timer_handler) + periodic snapshot of g_state -> widgets
 *   mqtt      libmosquitto loop; merges device/<sn>/report into g_state
 *   thumb     on gcode_file change: FTPS download -> plate_1.png -> scaled image -> g_state
 *   mock      (--mock) synthesises incremental reports like a printer would
 * No blocking network I/O ever runs on the LVGL thread; UI callbacks only call
 * mqtt_send(), which queues a packet in libmosquitto. */
#include "state.h"
#include "ui.h"
#include "mqtt_client.h"
#include "ftps_thumb.h"
#include "printer_discovery.h"
#include "log.h"

#include <linux/fb.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <sys/resource.h>

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_CONFIG "/etc/bambu-panel/config.ini"

static bp_config g_cfg;

static void on_signal(int sig)
{
    (void)sig;
    g_running = 0;
}

static void usage(FILE *out)
{
    fputs(
        "Usage: bambu-panel [options]\n"
        "  -c, --config FILE     read printer_ip / printer_sn / access_code / fb_device /\n"
        "                        evdev_device / swap_xy / invert_x / invert_y from FILE\n"
        "      --ip ADDR         printer IP        (override the config file)\n"
        "      --sn SERIAL       printer serial    (override)\n"
        "      --code CODE       printer access code (override)\n"
        "      --fb DEV          framebuffer, default /dev/fb0 (\"headless\": RAM buffer)\n"
        "      --evdev DEV       touch device, default auto-detect\n"
        "      --mock            simulate a printer (no MQTT/FTPS); commands are only logged\n"
        "      --headless        never open the framebuffer (dev machines)\n"
        "      --probe           show framebuffer and touch devices, then exit\n"
        "      --selftest [FILE] run logic self-tests; FILE = .3mf for the thumbnail pipeline\n"
        "      --exit-after SEC  exit after SEC seconds (testing)\n"
        "      --screenshot FILE write the last frame as binary PPM when headless\n"
        "  -v, --verbose         debug logging\n"
        "  -h, --help            this help\n", out);
}

/* ======================= --probe ======================= */
static int probe_main(const bp_config *cfg)
{
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    int fd = open(cfg->fb_device, O_RDWR);
    if (fd < 0 || ioctl(fd, FBIOGET_VSCREENINFO, &v) != 0 || ioctl(fd, FBIOGET_FSCREENINFO, &f) != 0) {
        LOGE("framebuffer %s: %s", cfg->fb_device, fd < 0 ? strerror(errno) : "FBIO ioctls failed");
        if (fd >= 0) close(fd);
    } else {
        close(fd);
        LOGI("framebuffer %s: %ux%u %ubpp, virtual %ux%u, line_length %u, smem_len %u, rgb %u/%u %u/%u %u/%u",
             cfg->fb_device, v.xres, v.yres, v.bits_per_pixel, v.xres_virtual, v.yres_virtual,
             f.line_length, f.smem_len, v.red.offset, v.red.length, v.green.offset, v.green.length,
             v.blue.offset, v.blue.length);
    }
    for (int i = 0; i < 10; i++) {
        char path[32], name[64] = "?";
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        int e = open(path, O_RDONLY | O_NONBLOCK);
        if (e < 0) continue;
        ioctl(e, EVIOCGNAME(sizeof name - 1), name);
        uint8_t abs[ABS_MAX / 8 + 1] = {0}, key[KEY_MAX / 8 + 1] = {0};
        ioctl(e, EVIOCGBIT(EV_ABS, sizeof abs), abs);
        ioctl(e, EVIOCGBIT(EV_KEY, sizeof key), key);
        int has_abs = abs[ABS_X / 8] & (1 << (ABS_X % 8));
        int btn = key[BTN_TOUCH / 8] & (1 << (BTN_TOUCH % 8));
        int pres = abs[ABS_PRESSURE / 8] & (1 << (ABS_PRESSURE % 8));
        printf("%-20s %-28s", path, name);
        if (has_abs) {
            struct input_absinfo x, y;
            ioctl(e, EVIOCGABS(ABS_X), &x);
            ioctl(e, EVIOCGABS(ABS_Y), &y);
            printf("touch: x=%d..%d y=%d..%d %s%s", x.minimum, x.maximum, y.minimum, y.maximum,
                   btn ? "BTN_TOUCH " : "", pres ? "ABS_PRESSURE" : "");
        } else {
            printf("(keys/other)");
        }
        putchar('\n');
        close(e);
    }
    return 0;
}

/* ======================= --selftest ======================= */
#define CHECK(cond, msg) do { if (cond) LOGI("PASS  %s", msg); else { LOGE("FAIL  %s", msg); fails++; } } while (0)

static int selftest_main(const char *file3mf)
{
    int fails = 0;
    bp_state st;
    state_init(&st);

    state_apply_report(&st,
        "{\"print\":{\"gcode_state\":\"RUNNING\",\"gcode_file\":\"Benchy \xE4\xB8\xAD\xE6\x96\x87.3mf\","
        "\"mc_percent\":10,\"mc_remaining_time\":80,\"layer_num\":5,\"total_layer_num\":200,"
        "\"nozzle_temper\":200.4,\"nozzle_target_temper\":220,\"bed_temper\":55.1,\"bed_target_temper\":60,"
        "\"lights_report\":[{\"node\":\"chamber_light\",\"mode\":\"off\"}]}}");
    CHECK(!strcmp(st.gcode_state, "RUNNING") && state_is_printing(&st), "full report: state RUNNING");
    CHECK(st.mc_percent == 10 && st.mc_remaining_time == 80 && st.layer_num == 5 && st.total_layer_num == 200,
          "full report: 10 percent, 80 min, layer 5/200");
    CHECK(st.nozzle_temper > 200 && st.nozzle_temper < 201 && st.nozzle_target == 220 &&
          st.bed_temper > 55 && st.bed_temper < 56 && st.bed_target == 60, "full report: temps 200.4/220, 55.1/60");
    CHECK(st.lights_on == 0 && strstr(st.gcode_file, "Benchy"), "full report: lights off, file name");

    /* incremental reports carry only the changed keys */
    state_apply_report(&st, "{\"print\":{\"mc_percent\":42}}");
    CHECK(st.mc_percent == 42, "incremental: percent -> 42");
    CHECK(st.mc_remaining_time == 80 && st.layer_num == 5 && st.nozzle_temper > 200 && st.nozzle_target == 220 &&
          strstr(st.gcode_file, "Benchy") && !strcmp(st.gcode_state, "RUNNING"),
          "incremental: every other field untouched");
    state_apply_report(&st, "{\"print\":{\"gcode_state\":\"PAUSE\"}}");
    CHECK(state_is_paused(&st) && st.mc_percent == 42, "incremental: PAUSE keeps progress");
    state_apply_report(&st, "{\"system\":{\"upTime\":100}}");
    CHECK(state_is_paused(&st), "unrelated section ignored");

    state_apply_report(&st,
        "{\"print\":{\"lights_report\":[{\"node\":\"chamber_light\",\"mode\":\"on\"}],"
        "\"msg\":[{\"module\":8,\"num\":4,\"level\":2}]},"
        "\"ams\":{\"ams\":[{\"id\":\"0\",\"tray_now\":\"2\",\"tray\":[{\"tray_type\":\"PLA\",\"tray_color\":\"#FF0000FF\"},"
        "{\"tray_type\":\"PETG\",\"tray_color\":\"#00FF00FF\"},{\"tray_type\":\"ABS\",\"tray_color\":\"#0000FFFF\"},null]}],"
        "\"tray_now_bits\":\"01\"}}");
    CHECK(st.lights_on == 1, "lights_report: on");
    CHECK(st.hms_count == 1 && !strcmp(st.hms[0], "0800-0004"), "msg: HMS 0800-0004");
    CHECK(st.ams_count == 1 && st.ams[0].tray_count == 3 && st.ams[0].tray[2].tray_color == 0x0000FF &&
          st.ams[0].tray_now == 2 && st.ams[0].active, "ams: 1 unit, 3 loaded slots, slot 2 feeding");
    state_apply_report(&st, "{\"print\":{\"msg\":[]}}");
    CHECK(st.hms_count == 0 && st.mc_percent == 42, "msg: empty array clears HMS only");
    state_apply_report(&st, "{\"ams\":{\"ams\":null}}");
    CHECK(st.ams_count == 0, "ams: null detaches the AMS");

    state_apply_report(&st, "not json");
    state_apply_report(&st, "{\"print\":null,\"ams\":[]}");
    CHECK(state_is_paused(&st) && st.mc_percent == 42, "garbage documents are ignored");

    if (file3mf) {
        bp_img_t img = {0};
        char err[160] = "";
        int rc = ftps_thumb_from_file(file3mf, THUMB_PNG_PATH, THUMB_MAX_W, THUMB_MAX_H, &img, err, sizeof err);
        CHECK(rc == 0, err[0] && rc ? err : "thumbnail pipeline");
        if (rc == 0) {
            LOGI("      %s -> %dx%d RGB565A8 (%u bytes), png kept at %s", file3mf, img.w, img.h,
                 (unsigned)img.w * img.h * 3, THUMB_PNG_PATH);
            free(img.data);
        }
    }

    LOGI("%s (%d failure%s)", fails ? "SELFTEST FAILED" : "SELFTEST PASSED", fails, fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}

/* ======================= --mock simulator ======================= */
static void mock_apply(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void mock_apply(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_state_mtx);
    state_apply_report(&g_state, buf);
    pthread_mutex_unlock(&g_state_mtx);
}

/* synthetic "printed part": a soft-edged disc with a green->blue gradient on transparent ground */
static void mock_hand_out_thumb(void)
{
    enum { W = 160, H = 160 };
    uint8_t *img = malloc(W * H * 3);
    if (!img) return;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            float dx = x - W / 2.f + 0.5f, dy = y - H / 2.f + 0.5f;
            float dist = sqrtf(dx * dx + dy * dy);
            int a = (int)((W / 2.f - 8.f - dist) * 16.f);
            a = a < 0 ? 0 : (a > 255 ? 255 : a);
            int r = (int)(40.f * x / W), g = (int)(150.f + 60.f * y / H), b = (int)(200.f - 150.f * x / W);
            uint16_t c = (uint16_t)(((r >> 3) << 11) | ((g >> 3) << 6) | (b >> 3));
            uint8_t *p = img + ((size_t)y * W + x) * 3;
            p[0] = (uint8_t)(c & 0xFF);
            p[1] = (uint8_t)(c >> 8);
            p[2] = (uint8_t)a;
        }
    }
    pthread_mutex_lock(&g_state_mtx);
    free(g_state.thumb_pending);
    g_state.thumb_pending = img;
    g_state.thumb_w = W;
    g_state.thumb_h = H;
    pthread_mutex_unlock(&g_state_mtx);
}

static void *mock_thread(void *arg)
{
    (void)arg;
    static const char *files[] = { "3D_Benchy.3mf", "\xE6\x89\x8B\xE6\x9C\xBA\xE6\x9E\xB6-v2 \xE6\xB5\x8B\xE8\xAF\x95.3mf",
                                   "Calibration_ Flower_ PETG_ 230C.3mf" };
    int job = 0, percent = 0, running = 0, idle_for = 0, hms_on = 0;
    float nozzle = 25, bed = 25;
    const char *state = "IDLE";

    for (int step = 0; g_running; step++) {
        /* react to UI commands the way the printer would */
        int cmd;
        while ((cmd = mqtt_take_last_cmd()) >= 0) {
            switch (cmd) {
            case MQTT_CMD_PAUSE:  if (running) { state = "PAUSE"; mock_apply("{\"print\":{\"gcode_state\":\"PAUSE\"}}"); } break;
            case MQTT_CMD_RESUME: if (running) { state = "RUNNING"; mock_apply("{\"print\":{\"gcode_state\":\"RUNNING\"}}"); } break;
            case MQTT_CMD_STOP:   running = 0; state = "IDLE"; percent = 0;
                                  mock_apply("{\"print\":{\"gcode_state\":\"IDLE\",\"mc_percent\":0,\"mc_remaining_time\":0,"
                                             "\"layer_num\":0,\"nozzle_target_temper\":0,\"bed_target_temper\":0}}"); break;
            case MQTT_CMD_LIGHT_ON:  mock_apply("{\"print\":{\"lights_report\":[{\"node\":\"chamber_light\",\"mode\":\"on\"}]}}"); break;
            case MQTT_CMD_LIGHT_OFF: mock_apply("{\"print\":{\"lights_report\":[{\"node\":\"chamber_light\",\"mode\":\"off\"}]}}"); break;
            case MQTT_CMD_PUSHALL:   mock_apply("{\"print\":{\"gcode_state\":\"%s\",\"mc_percent\":%d}}", state, percent); break;
            default: break;
            }
        }
        if (step == 2) {
            pthread_mutex_lock(&g_state_mtx);
            g_state.mqtt_connected = 1;
            pthread_mutex_unlock(&g_state_mtx);
            mock_apply("{\"info\":{\"module\":[{\"name\":\"ota\",\"sw_ver\":\"01.07.00.00\"}]}}");
        }
        /* job progress: 1 % per second, one alarm at 30 % that clears 5 % later */
        if (running && !strcmp(state, "RUNNING")) {
            percent = (percent + 1) % 101;
            if (percent == 30) { hms_on = 1; mock_apply("{\"print\":{\"msg\":[{\"module\":7,\"num\":4,\"level\":2}]}}"); }
            if (hms_on && percent == 35) { hms_on = 0; mock_apply("{\"print\":{\"msg\":[]}}"); }
            if (percent == 100) { running = 0; state = "FINISH"; mock_apply("{\"print\":{\"gcode_state\":\"FINISH\"}}"); }
        }
        /* thermal model: approach the targets while a job runs, cool down when idle */
        float nt = running ? 220.f : 25.f, bt = running ? 55.f : 25.f;
        nozzle += (nt - nozzle) * 0.15f;
        bed += (bt - bed) * 0.1f;
        if (running && !strcmp(state, "RUNNING"))
            mock_apply("{\"print\":{\"mc_percent\":%d,\"mc_remaining_time\":%d,\"layer_num\":%d,"
                       "\"nozzle_temper\":%.1f,\"bed_temper\":%.1f}}",
                       percent, (100 - percent) * 5 / 6, percent * 2, nozzle, bed);
        else if (fabsf(nozzle - nt) > 1.f || fabsf(bed - bt) > 1.f)
            mock_apply("{\"print\":{\"nozzle_temper\":%.1f,\"bed_temper\":%.1f}}", nozzle, bed);
        /* after a few idle seconds a new job appears, with its thumbnail */
        if (!running && ++idle_for >= 6) {
            idle_for = 0; running = 1; percent = 0; state = "RUNNING"; job++;
            mock_apply("{\"print\":{\"gcode_state\":\"RUNNING\",\"gcode_file\":\"%s\",\"mc_percent\":0,"
                       "\"mc_remaining_time\":83,\"layer_num\":0,\"total_layer_num\":200,"
                       "\"nozzle_target_temper\":220,\"bed_target_temper\":55},"
                       "\"ams\":{\"ams\":[{\"id\":\"0\",\"tray_now\":\"%d\",\"tray\":[{\"tray_type\":\"PLA\",\"tray_color\":\"#FF3B30FF\"},"
                       "{\"tray_type\":\"PLA\",\"tray_color\":\"#FFFFFFFF\"},{\"tray_type\":\"PETG\",\"tray_color\":\"#000000FF\"},null]}],"
                       "\"tray_now_bits\":\"01\"}}", files[(job - 1) % 3], (job - 1) % 2);
            mock_hand_out_thumb();
        }
        for (int i = 0; i < 10 && g_running; i++) usleep(100 * 1000);
    }
    return NULL;
}

static void *exit_timer_thread(void *arg)
{
    int secs = (int)(long)arg;
    for (int i = 0; i < secs * 10 && g_running; i++) usleep(100 * 1000);
    g_running = 0;
    return NULL;
}

/* ======================= main ======================= */
int main(int argc, char **argv)
{
    static struct option opts[] = {
        { "config", required_argument, NULL, 'c' }, { "ip", required_argument, NULL, 'i' },
        { "sn", required_argument, NULL, 's' },     { "code", required_argument, NULL, 'a' },
        { "fb", required_argument, NULL, 'f' },     { "evdev", required_argument, NULL, 'e' },
        { "mock", no_argument, NULL, 'M' },         { "headless", no_argument, NULL, 'H' },
        { "probe", no_argument, NULL, 'P' },        { "selftest", no_argument, NULL, 'T' },
        { "discover", no_argument, NULL, 'D' },
        { "exit-after", required_argument, NULL, 'x' }, { "screenshot", required_argument, NULL, 'S' },
        { "verbose", no_argument, NULL, 'v' },      { "help", no_argument, NULL, 'h' },
        { NULL, 0, NULL, 0 }
    };
    const char *config_path = NULL, *screenshot = NULL;
    const char *o_ip = NULL, *o_sn = NULL, *o_code = NULL, *o_fb = NULL, *o_evdev = NULL;
    int mock = 0, headless = 0, probe = 0, selftest = 0, discover = 0, exit_after = 0;
    state_config_defaults(&g_cfg);

    int o;
    while ((o = getopt_long(argc, argv, "c:i:s:a:f:e:MHPTDx:S:vh", opts, NULL)) != -1) {
        switch (o) {
        case 'c': config_path = optarg; break;
        case 'i': o_ip = optarg; break;
        case 's': o_sn = optarg; break;
        case 'a': o_code = optarg; break;
        case 'f': o_fb = optarg; break;
        case 'e': o_evdev = optarg; break;
        case 'M': mock = 1; break;
        case 'H': headless = 1; break;
        case 'P': probe = 1; break;
        case 'D': discover = 1; break;
        case 'T': selftest = 1; break;
        case 'x': exit_after = atoi(optarg); break;
        case 'S': screenshot = optarg; break;
        case 'v': log_set_verbose(1); break;
        default: usage(o == 'h' ? stdout : stderr); return o == 'h' ? 0 : 2;
        }
    }
    const char *test_file = (selftest && optind < argc && argv[optind][0] != '-') ? argv[optind] : NULL;

    if (!config_path && !access(DEFAULT_CONFIG, R_OK)) config_path = DEFAULT_CONFIG;
    char err[128] = "";
    if (config_path && state_config_load(&g_cfg, config_path, err, sizeof err)) {
        LOGE("%s", err);
        return 2;
    }
    /* command line wins over the config file */
    if (o_ip)    snprintf(g_cfg.printer_ip, sizeof g_cfg.printer_ip, "%s", o_ip);
    if (o_sn)    snprintf(g_cfg.printer_sn, sizeof g_cfg.printer_sn, "%s", o_sn);
    if (o_code)  snprintf(g_cfg.access_code, sizeof g_cfg.access_code, "%s", o_code);
    if (o_fb)    snprintf(g_cfg.fb_device, sizeof g_cfg.fb_device, "%s", o_fb);
    if (o_evdev) snprintf(g_cfg.evdev_device, sizeof g_cfg.evdev_device, "%s", o_evdev);
    if (probe) return probe_main(&g_cfg);
    if (selftest) return selftest_main(test_file);
    if (discover) {
        bp_discovered_t list[8];
        int n = bp_discover(list, 8, 6000);
        for (int i = 0; i < n; i++) printf("%-16s %s\n", list[i].ip, list[i].sn);
        if (!n) LOGI("no printers answered the SSDP discovery");
        return n == 0 ? 1 : 0;
    }

    state_init(&g_state);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    LOGI("bambu-panel starting (%s mode, fb=%s, touch=%s)", mock ? "mock" : "live",
         headless ? "headless" : g_cfg.fb_device, g_cfg.evdev_device);
    if (!mock && (!g_cfg.printer_ip[0] && !g_cfg.printer_sn[0])) {
        LOGE("printer_sn (plus access_code) is required; with printer_sn alone the IP is "
             "discovered via SSDP, or set printer_ip explicitly. Use --discover to scan.");
        return 2;
    }
    if (!mock && g_cfg.printer_sn[0] && !g_cfg.printer_ip[0]) {
        LOGI("printer_ip not set: discovering %s via SSDP...", g_cfg.printer_sn);
        if (bp_discover_ip_for_sn(g_cfg.printer_sn, g_cfg.printer_ip, sizeof g_cfg.printer_ip) != 0) {
            LOGE("discovery failed — check the printer is on the same network, or set printer_ip");
            return 2;
        }
    }
    if (!mock && (!g_cfg.printer_sn[0] || !g_cfg.access_code[0])) {
        LOGE("printer_sn and access_code are required (config file or --sn/--code); "
             "use --mock to run without a printer");
        return 2;
    }
    if (ui_init(&g_cfg, headless) != 0) {
        LOGE("display initialisation failed");
        return 1;
    }

    pthread_t t;
    if (mock) {
        pthread_create(&t, NULL, mock_thread, NULL);
        pthread_detach(t);
    } else {
        if (mqtt_start(&g_cfg) != 0) return 1;
        if (ftps_thumb_start(&g_cfg) != 0) LOGW("thumbnail worker not started, continuing without thumbnails");
    }
    if (exit_after > 0) {
        pthread_create(&t, NULL, exit_timer_thread, (void *)(long)exit_after);
        pthread_detach(t);
    }

    ui_run();

    LOGI("shutting down");
    mqtt_stop();
    ftps_thumb_stop();
    ui_shutdown(screenshot);
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    LOGI("peak RSS %ld KB", (long)ru.ru_maxrss);
    return 0;
}
