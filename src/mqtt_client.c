/* bambu-panel: A1 mini LAN MQTT worker (TLS :8883, user "bblp", password = access code). */
#include "mqtt_client.h"
#include "log.h"
#include "ticks.h"


#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>

#define TOPIC_REPORT_FMT  "device/%s/report"
#define TOPIC_REQUEST_FMT "device/%s/request"
#define MAX_REPORT_BYTES  16384

static char s_topic_report[128];
static char s_topic_request[128];
static int  s_started;
static int  s_last_cmd = -1;

/* JSON payload of a printer command (also used by the mock build for logging). */
static const char *cmd_json(char *buf, size_t n, mqtt_cmd_t cmd, int seq)
{
    switch (cmd) {
    case MQTT_CMD_PAUSE:
        snprintf(buf, n, "{\"print\":{\"command\":\"pause\",\"sequence_id\":\"%d\"}}", seq);
        break;
    case MQTT_CMD_RESUME:
        snprintf(buf, n, "{\"print\":{\"command\":\"resume\",\"sequence_id\":\"%d\"}}", seq);
        break;
    case MQTT_CMD_STOP:
        snprintf(buf, n, "{\"print\":{\"command\":\"stop\",\"sequence_id\":\"%d\"}}", seq);
        break;
    case MQTT_CMD_LIGHT_ON:
    case MQTT_CMD_LIGHT_OFF:
        snprintf(buf, n, "{\"ledctrl\":{\"led_node\":\"chamber_light\",\"led_mode\":\"%s\",\"sequence_id\":\"%d\"}}",
                 cmd == MQTT_CMD_LIGHT_ON ? "on" : "off", seq);
        break;
    case MQTT_CMD_PUSHALL:
        snprintf(buf, n, "{\"pushing\":{\"sequence_id\":\"%d\",\"command\":\"pushall\"}}", seq);
        break;
    case MQTT_CMD_SPEED_SILENT:
    case MQTT_CMD_SPEED_NORMAL:
    case MQTT_CMD_SPEED_SPORT:
        snprintf(buf, n, "{\"print\":{\"command\":\"speed\",\"level\":\"%d\",\"sequence_id\":\"%d\"}}",
                 cmd == MQTT_CMD_SPEED_SILENT ? 1 : cmd == MQTT_CMD_SPEED_NORMAL ? 2 : 3, seq);
        break;
    default:
        buf[0] = 0;
    }
    return buf;
}

int mqtt_take_last_cmd(void)
{
    int cmd = s_last_cmd;
    s_last_cmd = -1;
    return cmd;
}

#if HAVE_MQTT

#include <mosquitto.h>

static struct mosquitto *s_mosq;
static int s_seq = 1;
static pthread_t s_thread;
static bp_config s_cfg_copy;   /* the worker thread's own copy of the config */
static char s_ca_in_use[128];  /* CA file the live client was built with */
static pthread_mutex_t s_mosq_mtx = PTHREAD_MUTEX_INITIALIZER;

/* libmosquitto 1.x verifies the certificate chain even with tls_insecure_set(true)
 * (that flag only skips the hostname check), so the printer's self-signed certificate
 * must be pinned. On first connect we fetch it with openssl s_client (TOFU) and keep
 * it in PIN_PATH; it then acts as its own trust anchor. While no pin exists we point
 * TLS at the system bundle: the loop keeps failing and retrying, and each retry runs
 * the pinning step again until the printer answers. */
#define PIN_DIR  "/var/lib/bambu-panel"
#define PIN_PATH PIN_DIR "/printer-ca.pem"

static const char *find_ca_file(void)
{
    static const char *sys_ca = "/etc/ssl/certs/ca-certificates.crt";

    if (access(PIN_PATH, R_OK) == 0) return PIN_PATH;
    if (access(sys_ca, R_OK) == 0) return sys_ca;
    return NULL;   /* mosquitto_tls_set tolerates both paths being NULL */
}

/* (Re)apply the TLS parameters with the given CA file. */
static int tls_setup(struct mosquitto *mosq, const char *ca)
{
    int rc = mosquitto_tls_set(mosq, ca, NULL, NULL, NULL, NULL);
    if (rc == MOSQ_ERR_SUCCESS) rc = mosquitto_tls_opts_set(mosq, 1 /*SSL_VERIFY_PEER*/, NULL, NULL);
    if (rc == MOSQ_ERR_SUCCESS) rc = mosquitto_tls_insecure_set(mosq, true);
    if (rc == MOSQ_ERR_SUCCESS) rc = mosquitto_reconnect_delay_set(mosq, 2, 30, true);
    return rc;
}

/* Fetch and pin the printer certificate (TOFU). Runs before every connect until it
 * succeeds once; the pin then persists across restarts. On success the live client
 * switches over to trusting the pin (tls_setup with the pinned certificate). */
static void try_pin_printer(const bp_config *cfg)
{
    if (access(PIN_PATH, R_OK) == 0) return;

    if (mkdir(PIN_DIR, 0755) != 0 && errno != EEXIST) return;
    char cmd[512];
    snprintf(cmd, sizeof cmd,
             "timeout 10 openssl s_client -connect %s:%d -showcerts </dev/null 2>/dev/null | "
             "awk '/BEGIN CERTIFICATE/,/END CERTIFICATE/' > " PIN_PATH ".tmp && "
             "grep -q 'BEGIN CERTIFICATE' " PIN_PATH ".tmp && mv " PIN_PATH ".tmp " PIN_PATH,
             cfg->printer_ip, cfg->mqtt_port);
    if (system(cmd) != 0) return;
    LOGI("mqtt: pinned printer certificate from %s:%d (%s)", cfg->printer_ip, cfg->mqtt_port, PIN_PATH);
    tls_setup(s_mosq, PIN_PATH);
}

static void set_connected(int v)
{
    pthread_mutex_lock(&g_state_mtx);
    g_state.mqtt_connected = v;
    pthread_mutex_unlock(&g_state_mtx);
}

static void on_connect(struct mosquitto *mosq, void *ud, int rc)
{
    (void)ud;
    if (rc != 0) {
        LOGW("mqtt: connect refused (rc=%d)", rc);
        return;
    }
    mosquitto_subscribe(mosq, NULL, s_topic_report, 0);
    set_connected(1);
    LOGI("mqtt: connected, subscribed %s", s_topic_report);
    mqtt_send(MQTT_CMD_PUSHALL);
}

static void on_disconnect(struct mosquitto *mosq, void *ud, int rc)
{
    (void)mosq; (void)ud;
    set_connected(0);
    LOGW("mqtt: disconnected (rc=%d), reconnecting", rc);
}

static void on_message(struct mosquitto *mosq, void *ud, const struct mosquitto_message *msg)
{
    (void)mosq; (void)ud;
    if (!msg->payload || msg->payloadlen <= 0) return;
    char buf[MAX_REPORT_BYTES];
    size_t n = (size_t)msg->payloadlen < sizeof buf - 1 ? (size_t)msg->payloadlen : sizeof buf - 1;
    memcpy(buf, msg->payload, n);
    buf[n] = 0;

    LOGD("mqtt: report %u bytes on %s", (unsigned)n, msg->topic);
    pthread_mutex_lock(&g_state_mtx);
    state_apply_report(&g_state, buf);
    pthread_mutex_unlock(&g_state_mtx);
}

/* libmosquitto's loop_forever reconnects by itself after a connection loss; the outer
 * loop here also covers the initial connect (printer switched off) with back-off. */
/* Create and connect the client. Called from the worker thread with the best CA file
 * available; if the pin appears later, the whole client is rebuilt (libmosquitto 1.x
 * does not support re-configuring TLS on a live client). */
static struct mosquitto *mqtt_create(const bp_config *cfg)
{
    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    char id[48];
    snprintf(id, sizeof id, "bambu-panel-%04x%04x", rand() & 0xffff, rand() & 0xffff);

    struct mosquitto *m = mosquitto_new(id, true, NULL);
    if (!m) {
        LOGE("mqtt: mosquitto_new failed (out of memory)");
        return NULL;
    }
    mosquitto_threaded_set(m, true);
    mosquitto_username_pw_set(m, "bblp", cfg->access_code);

    const char *ca = find_ca_file();
    snprintf(s_ca_in_use, sizeof s_ca_in_use, "%s", ca ? ca : "");
    int rc = tls_setup(m, ca);
    if (rc != MOSQ_ERR_SUCCESS) {
        LOGE("mqtt: TLS setup failed: %s", mosquitto_strerror(rc));
        mosquitto_destroy(m);
        return NULL;
    }
    mosquitto_connect_callback_set(m, on_connect);
    mosquitto_disconnect_callback_set(m, on_disconnect);
    mosquitto_message_callback_set(m, on_message);

    rc = mosquitto_connect_async(m, cfg->printer_ip, cfg->mqtt_port, 60);
    if (rc != MOSQ_ERR_SUCCESS) {
        LOGE("mqtt: connect to %s:%d failed: %s", cfg->printer_ip, cfg->mqtt_port, mosquitto_strerror(rc));
        mosquitto_destroy(m);
        return NULL;
    }
    LOGI("mqtt: connecting to %s:%d (sn %s, CA %s)", cfg->printer_ip, cfg->mqtt_port, cfg->printer_sn,
         s_ca_in_use[0] ? s_ca_in_use : "none");
    return m;
}

static void *mqtt_thread(void *arg)
{
    const bp_config *cfg = arg;
    int backoff = 2;
    while (g_running) {
        try_pin_printer(cfg);

        pthread_mutex_lock(&s_mosq_mtx);
        if (!s_mosq) s_mosq = mqtt_create(cfg);
        struct mosquitto *m = s_mosq;
        pthread_mutex_unlock(&s_mosq_mtx);
        if (!m) {
            for (int i = 0; i < 5 && g_running; i++) sleep(1);
            continue;
        }

        /* Short-cycle loop with a report watchdog: some printer firmware builds stop
         * pushing reports after a while (observed mid-print, cloud mode). A printing
         * panel that sees no report for 5 minutes forces a reconnect — the printer
         * resumes pushing after the re-subscribe + pushall. */
        int stuck = 0;
        while (g_running) {
            int rc = mosquitto_loop(m, 200, 1);
            if (rc != MOSQ_ERR_SUCCESS) break;
            pthread_mutex_lock(&g_state_mtx);
            uint32_t last = g_state.last_report_ms;
            int printing = state_is_printing(&g_state) || state_is_paused(&g_state);
            pthread_mutex_unlock(&g_state_mtx);
            if (printing && last && bp_tick_ms() - last > 300000u) {
                LOGW("mqtt: printing but no report for 5 min — forcing reconnect");
                mosquitto_disconnect(m);
                stuck = 1;
                break;
            }
        }

        int rc = stuck ? MOSQ_ERR_CONN_LOST : mosquitto_loop_forever(m, 200, 1);
        set_connected(0);
        if (!g_running) break;

        /* a pin that appeared since the client was built requires a rebuild */
        const char *ca = find_ca_file();
        int rebuild = ca && strcmp(ca, s_ca_in_use) != 0;
        LOGW("mqtt: loop ended (%s), %s in %ds", mosquitto_strerror(rc),
             rebuild ? "rebuilding with pinned certificate" : "retrying", backoff);
        for (int i = 0; i < backoff && g_running; i++) sleep(1);
        if (!g_running) break;

        pthread_mutex_lock(&s_mosq_mtx);
        if (rebuild) {
            mosquitto_destroy(s_mosq);
            s_mosq = NULL;
        } else {
            mosquitto_reconnect(s_mosq);
        }
        pthread_mutex_unlock(&s_mosq_mtx);
        if (backoff < 30) backoff *= 2;
    }
    return NULL;
}

static int publish(const char *json)
{
    pthread_mutex_lock(&s_mosq_mtx);
    int rc = s_mosq ? mosquitto_publish(s_mosq, NULL, s_topic_request, (int)strlen(json), json, 0, 0)
                    : MOSQ_ERR_NO_CONN;
    pthread_mutex_unlock(&s_mosq_mtx);
    if (rc != MOSQ_ERR_SUCCESS) LOGW("mqtt: publish failed: %s", mosquitto_strerror(rc));
    return rc == MOSQ_ERR_SUCCESS ? 0 : -1;
}

int mqtt_start(const bp_config *cfg)
{
    s_cfg_copy = *cfg;
    mosquitto_lib_init();
    snprintf(s_topic_report, sizeof s_topic_report, TOPIC_REPORT_FMT, cfg->printer_sn);
    snprintf(s_topic_request, sizeof s_topic_request, TOPIC_REQUEST_FMT, cfg->printer_sn);

    if (pthread_create(&s_thread, NULL, mqtt_thread, &s_cfg_copy) != 0) {
        LOGE("mqtt: cannot start worker thread");
        return -1;
    }
    pthread_detach(s_thread);
    s_started = 1;
    return 0;
}

void mqtt_stop(void)
{
    if (!s_started) return;
    pthread_mutex_lock(&s_mosq_mtx);
    if (s_mosq) mosquitto_disconnect(s_mosq);   /* unblocks the loop if it is waiting on the socket */
    pthread_mutex_unlock(&s_mosq_mtx);
    s_started = 0;
}

int mqtt_send(mqtt_cmd_t cmd)
{
    char json[256];
    cmd_json(json, sizeof json, cmd, s_seq++);
    s_last_cmd = cmd;
    LOGI("mqtt: send %s", json);
    return publish(json);
}

#else /* !HAVE_MQTT: mock build — log the command instead of publishing it */

int mqtt_start(const bp_config *cfg)
{
    (void)cfg;
    LOGI("mock: built without libmosquitto, commands are only logged");
    return 0;
}

void mqtt_stop(void) {}

int mqtt_send(mqtt_cmd_t cmd)
{
    char json[256];
    s_last_cmd = cmd;
    LOGI("[mock] would publish to device/<sn>/request: %s", cmd_json(json, sizeof json, cmd, 0));
    return 0;
}

#endif /* HAVE_MQTT */
