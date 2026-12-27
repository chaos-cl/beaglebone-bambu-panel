/* wifi.c - connman D-Bus client (see wifi.h). */
#define _GNU_SOURCE
#include "wifi.h"

#include <dbus/dbus.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CONNMAN_BUS        "net.connman"
#define CONNMAN_MGR        "net.connman.Manager"
#define CONNMAN_SVC        "net.connman.Service"
#define CONNMAN_TECH       "net.connman.Technology"
#define CONNMAN_AGENT      "net.connman.Agent"
#define WIFI_TECH_PATH     "/net/connman/technology/wifi"
#define AGENT_PATH         "/reppo/agent"

static DBusConnection *g_conn;
static wifi_net_t      g_nets[WIFI_MAX_NETS];
static int             g_net_count;
static char            g_pending_path[152];
static char            g_pending_psk[80];
static char            g_last_error[96];
static bool            g_agent_registered;

/* ---- small helpers ---- */

static void copy_str(char *dst, size_t dstlen, const char *src)
{
    if (!dst || dstlen == 0) return;
    if (!src) { dst[0] = 0; return; }
    snprintf(dst, dstlen, "%s", src);
}

static void set_err(const char *what, const char *detail)
{
    if (detail) snprintf(g_last_error, sizeof g_last_error, "%s: %s", what, detail);
    else snprintf(g_last_error, sizeof g_last_error, "%s", what);
    fprintf(stderr, "wifi: %s\n", g_last_error);
}

/* ---- agent: answers connman's RequestInput with the pending passphrase ---- */

static void agent_send_empty_reply(DBusMessage *msg)
{
    DBusMessage *r = dbus_message_new_method_return(msg);
    if (!r) return;
    dbus_connection_send(g_conn, r, NULL);
    dbus_connection_flush(g_conn);
    dbus_message_unref(r);
}

static void agent_handle_request_input(DBusMessage *msg)
{
    const char *svc = "";
    DBusMessageIter it;
    if (dbus_message_iter_init(msg, &it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_OBJECT_PATH) {
        dbus_message_iter_get_basic(&it, &svc);
    }
    bool have_psk = g_pending_psk[0] != 0 &&
                    (g_pending_path[0] == 0 || strcmp(svc, g_pending_path) == 0);

    fprintf(stderr, "wifi: agent RequestInput(%s) -> %s\n", svc ? svc : "?",
            have_psk ? "passphrase" : "cancel");

    DBusMessage *r = dbus_message_new_method_return(msg);
    if (!r) return;
    DBusMessageIter ai, di;
    dbus_message_iter_init_append(r, &ai);
    dbus_message_iter_open_container(&ai, DBUS_TYPE_ARRAY, "{sv}", &di);
    if (have_psk) {
        DBusMessageIter de, var;
        const char *key = "Passphrase";
        dbus_message_iter_open_container(&di, DBUS_TYPE_DICT_ENTRY, NULL, &de);
        dbus_message_iter_append_basic(&de, DBUS_TYPE_STRING, &key);
        dbus_message_iter_open_container(&de, DBUS_TYPE_VARIANT, "s", &var);
        dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &g_pending_psk);
        dbus_message_iter_close_container(&de, &var);
        dbus_message_iter_close_container(&di, &de);
    }
    dbus_message_iter_close_container(&ai, &di);
    dbus_connection_send(g_conn, r, NULL);
    dbus_connection_flush(g_conn);
    dbus_message_unref(r);
    /* one attempt per passphrase: a second RequestInput means it was wrong */
    g_pending_psk[0] = 0;
}

static DBusHandlerResult agent_message(DBusConnection *c, DBusMessage *msg, void *user_data)
{
    (void)c;
    (void)user_data;
    if (!dbus_message_has_interface(msg, CONNMAN_AGENT)) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

    if (dbus_message_is_method_call(msg, CONNMAN_AGENT, "RequestInput")) {
        agent_handle_request_input(msg);
        return DBUS_HANDLER_RESULT_HANDLED;
    }
    if (dbus_message_is_method_call(msg, CONNMAN_AGENT, "ReportError")) {
        const char *svc = "";
        const char *err = "";
        DBusMessageIter it;
        if (dbus_message_iter_init(msg, &it)) {
            if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_OBJECT_PATH) {
                dbus_message_iter_get_basic(&it, &svc);
            }
            if (dbus_message_iter_next(&it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRING) {
                dbus_message_iter_get_basic(&it, &err);
            }
        }
        snprintf(g_last_error, sizeof g_last_error, "%s", err ? err : "error");
        fprintf(stderr, "wifi: agent ReportError(%s, %s)\n", svc ? svc : "?", err ? err : "?");
        agent_send_empty_reply(msg);
        return DBUS_HANDLER_RESULT_HANDLED;
    }
    /* Release / Cancel / RequestBrowser: acknowledge and move on */
    agent_send_empty_reply(msg);
    return DBUS_HANDLER_RESULT_HANDLED;
}

static const DBusObjectPathVTable g_agent_vtable = {
    .message_function = agent_message,
};

static int register_agent(void)
{
    if (!g_conn) return -1;
    DBusMessage *m = dbus_message_new_method_call(CONNMAN_BUS, "/", CONNMAN_MGR, "RegisterAgent");
    if (!m) return -1;
    const char *path = AGENT_PATH;
    dbus_message_append_args(m, DBUS_TYPE_OBJECT_PATH, &path, DBUS_TYPE_INVALID);

    DBusError err;
    dbus_error_init(&err);
    DBusMessage *reply = dbus_connection_send_with_reply_and_block(g_conn, m, 2000, &err);
    int rc = 0;
    if (!reply) {
        set_err("RegisterAgent", err.message);
        g_agent_registered = false;
        rc = -1;
    } else {
        dbus_message_unref(reply);
        g_agent_registered = true;
    }
    dbus_error_free(&err);
    dbus_message_unref(m);
    return rc;
}

/* ---- lifetime ---- */

int wifi_init(void)
{
    if (g_conn) return 0;

    DBusError err;
    dbus_error_init(&err);
    g_conn = dbus_bus_get(DBUS_BUS_SYSTEM, &err);
    if (!g_conn) {
        set_err("dbus_bus_get", err.message);
        dbus_error_free(&err);
        return -1;
    }
    dbus_error_free(&err);
    dbus_connection_set_exit_on_disconnect(g_conn, FALSE);

    if (!dbus_connection_register_object_path(g_conn, AGENT_PATH, &g_agent_vtable, NULL)) {
        set_err("register_object_path", NULL);
    }
    register_agent();

    /* Make sure the wifi radio is powered (it is by default on this image). */
    DBusMessage *m = dbus_message_new_method_call(CONNMAN_BUS, WIFI_TECH_PATH, CONNMAN_TECH, "SetProperty");
    if (m) {
        DBusMessageIter it, var;
        const char *prop = "Powered";
        dbus_bool_t on = TRUE;
        dbus_message_iter_init_append(m, &it);
        dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &prop);
        dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "b", &var);
        dbus_message_iter_append_basic(&var, DBUS_TYPE_BOOLEAN, &on);
        dbus_message_iter_close_container(&it, &var);
        DBusMessage *r = dbus_connection_send_with_reply_and_block(g_conn, m, 2000, &err);
        if (r) dbus_message_unref(r);
        dbus_error_free(&err);
        dbus_message_unref(m);
    }
    return 0;
}

void wifi_deinit(void)
{
    if (!g_conn) return;
    dbus_connection_unregister_object_path(g_conn, AGENT_PATH);
    dbus_connection_unref(g_conn);
    g_conn = NULL;
    g_agent_registered = false;
}

void wifi_pump(void)
{
    if (!g_conn) return;
    dbus_connection_read_write_dispatch(g_conn, 0);
}

const char *wifi_last_error(void)
{
    return g_last_error;
}

/* ---- GetServices parsing ---- */

typedef struct {
    char type[12];
} parse_ctx_t;

static void parse_ipv4_dict(DBusMessageIter *variant, wifi_net_t *net, bool cfg)
{
    if (dbus_message_iter_get_arg_type(variant) != DBUS_TYPE_ARRAY) return;
    DBusMessageIter arr;
    dbus_message_iter_recurse(variant, &arr);
    while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter de, var;
        dbus_message_iter_recurse(&arr, &de);
        if (dbus_message_iter_get_arg_type(&de) == DBUS_TYPE_STRING) {
            const char *key = NULL;
            dbus_message_iter_get_basic(&de, &key);
            dbus_message_iter_next(&de);
            if (dbus_message_iter_get_arg_type(&de) == DBUS_TYPE_VARIANT) {
                dbus_message_iter_recurse(&de, &var);
                if (dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_STRING) {
                    const char *val = NULL;
                    dbus_message_iter_get_basic(&var, &val);
                    if (key && val) {
                        if (!strcmp(key, "Method")) {
                            if (cfg) copy_str(net->cfg_method, sizeof net->cfg_method, val);
                        } else if (!strcmp(key, "Address")) {
                            if (cfg) copy_str(net->cfg_ip, sizeof net->cfg_ip, val);
                            else copy_str(net->ip, sizeof net->ip, val);
                        } else if (!strcmp(key, "Netmask")) {
                            if (cfg) copy_str(net->cfg_mask, sizeof net->cfg_mask, val);
                        } else if (!strcmp(key, "Gateway")) {
                            if (cfg) copy_str(net->cfg_gw, sizeof net->cfg_gw, val);
                        }
                    }
                }
            }
        }
        dbus_message_iter_next(&arr);
    }
}

static void parse_string_array(DBusMessageIter *variant, char *out, size_t outlen, bool comma)
{
    if (dbus_message_iter_get_arg_type(variant) != DBUS_TYPE_ARRAY) return;
    DBusMessageIter arr;
    dbus_message_iter_recurse(variant, &arr);
    size_t used = 0;
    out[0] = 0;
    while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRING) {
        const char *s = NULL;
        dbus_message_iter_get_basic(&arr, &s);
        if (s && s[0]) {
            int n = snprintf(out + used, outlen - used, "%s%s", used ? "," : "", s);
            if (n < 0 || (size_t)n >= outlen - used) break;
            used += (size_t)n;
        }
        dbus_message_iter_next(&arr);
    }
    (void)comma;
}

static void parse_security(DBusMessageIter *variant, wifi_net_t *net)
{
    if (dbus_message_iter_get_arg_type(variant) != DBUS_TYPE_ARRAY) return;
    DBusMessageIter arr;
    dbus_message_iter_recurse(variant, &arr);
    net->sec = WIFI_SEC_OPEN;
    while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRING) {
        const char *s = NULL;
        dbus_message_iter_get_basic(&arr, &s);
        if (s) {
            if (!strcmp(s, "psk") || !strcmp(s, "ieee8021x") || !strcmp(s, "wps")) net->sec = WIFI_SEC_PSK;
            else if (!strcmp(s, "wep") && net->sec == WIFI_SEC_OPEN) net->sec = WIFI_SEC_WEP;
        }
        dbus_message_iter_next(&arr);
    }
}

static bool parse_service(const char *path, DBusMessageIter *dict, wifi_net_t *net)
{
    memset(net, 0, sizeof *net);
    parse_ctx_t ctx = { .type = "" };
    copy_str(net->path, sizeof net->path, path);

    while (dbus_message_iter_get_arg_type(dict) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter de, var;
        dbus_message_iter_recurse(dict, &de);
        const char *key = NULL;
        if (dbus_message_iter_get_arg_type(&de) == DBUS_TYPE_STRING) {
            dbus_message_iter_get_basic(&de, &key);
            dbus_message_iter_next(&de);
            if (key && dbus_message_iter_get_arg_type(&de) == DBUS_TYPE_VARIANT) {
                dbus_message_iter_recurse(&de, &var);
                int t = dbus_message_iter_get_arg_type(&var);
                if (!strcmp(key, "Name") && t == DBUS_TYPE_STRING) {
                    const char *s = NULL;
                    dbus_message_iter_get_basic(&var, &s);
                    copy_str(net->ssid, sizeof net->ssid, s);
                } else if (!strcmp(key, "Type") && t == DBUS_TYPE_STRING) {
                    const char *s = NULL;
                    dbus_message_iter_get_basic(&var, &s);
                    copy_str(ctx.type, sizeof ctx.type, s);
                } else if (!strcmp(key, "State") && t == DBUS_TYPE_STRING) {
                    const char *s = NULL;
                    dbus_message_iter_get_basic(&var, &s);
                    copy_str(net->state, sizeof net->state, s);
                } else if (!strcmp(key, "Error") && t == DBUS_TYPE_STRING) {
                    const char *s = NULL;
                    dbus_message_iter_get_basic(&var, &s);
                    copy_str(net->error, sizeof net->error, s);
                } else if (!strcmp(key, "Strength") && t == DBUS_TYPE_BYTE) {
                    dbus_uint32_t v = 0;
                    dbus_message_iter_get_basic(&var, &v);
                    net->strength = (int)(v & 0xff);
                } else if (!strcmp(key, "Favorite") && t == DBUS_TYPE_BOOLEAN) {
                    dbus_bool_t v = 0;
                    dbus_message_iter_get_basic(&var, &v);
                    net->favorite = v != 0;
                } else if (!strcmp(key, "Security")) {
                    parse_security(&var, net);
                } else if (!strcmp(key, "IPv4")) {
                    parse_ipv4_dict(&var, net, false);
                } else if (!strcmp(key, "IPv4.Configuration")) {
                    parse_ipv4_dict(&var, net, true);
                } else if (!strcmp(key, "Nameservers")) {
                    parse_string_array(&var, net->dns, sizeof net->dns, true);
                } else if (!strcmp(key, "Nameservers.Configuration")) {
                    parse_string_array(&var, net->cfg_dns, sizeof net->cfg_dns, true);
                }
            }
        }
        dbus_message_iter_next(dict);
    }

    if (strcmp(ctx.type, "wifi") != 0) return false;
    if (net->ssid[0] == 0) return false;
    net->connected = !strcmp(net->state, "online") || !strcmp(net->state, "ready");
    return true;
}

static int net_rank(const wifi_net_t *n)
{
    return (n->connected ? 1000 : 0) + (n->favorite ? 500 : 0) + n->strength;
}

static int net_cmp(const void *a, const void *b)
{
    const wifi_net_t *x = a, *y = b;
    int rx = net_rank(x), ry = net_rank(y);
    if (rx != ry) return ry - rx;
    return strcmp(x->ssid, y->ssid);
}

int wifi_refresh(void)
{
    if (!g_conn) return -1;
    dbus_connection_read_write_dispatch(g_conn, 0);

    DBusMessage *m = dbus_message_new_method_call(CONNMAN_BUS, "/", CONNMAN_MGR, "GetServices");
    if (!m) return -1;
    DBusError err;
    dbus_error_init(&err);
    DBusMessage *reply = dbus_connection_send_with_reply_and_block(g_conn, m, 1500, &err);
    dbus_message_unref(m);
    if (!reply) {
        set_err("GetServices", err.message);
        dbus_error_free(&err);
        return -1;
    }
    dbus_error_free(&err);

    int count = 0;
    DBusMessageIter it;
    if (dbus_message_iter_init(reply, &it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY) {
        DBusMessageIter arr;
        dbus_message_iter_recurse(&it, &arr);
        while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRUCT) {
            DBusMessageIter st;
            dbus_message_iter_recurse(&arr, &st);
            const char *path = NULL;
            if (dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_OBJECT_PATH) {
                dbus_message_iter_get_basic(&st, &path);
                if (dbus_message_iter_next(&st) && dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_ARRAY &&
                    count < WIFI_MAX_NETS && path) {
                    DBusMessageIter dict;
                    dbus_message_iter_recurse(&st, &dict);
                    if (parse_service(path, &dict, &g_nets[count])) count++;
                }
            }
            dbus_message_iter_next(&arr);
        }
    }
    dbus_message_unref(reply);

    qsort(g_nets, (size_t)count, sizeof g_nets[0], net_cmp);
    g_net_count = count;
    return count;
}

const wifi_net_t *wifi_nets(int *count)
{
    if (count) *count = g_net_count;
    return g_nets;
}

const wifi_net_t *wifi_find(const char *path)
{
    if (!path) return NULL;
    for (int i = 0; i < g_net_count; i++)
        if (!strcmp(g_nets[i].path, path)) return &g_nets[i];
    return NULL;
}

/* ---- actions ---- */

static void noop_reply(DBusPendingCall *pc, void *data)
{
    (void)data;
    DBusMessage *reply = dbus_pending_call_steal_reply(pc);
    if (reply) {
        if (dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_ERROR) {
            const char *name = dbus_message_get_error_name(reply);
            const char *txt = NULL;
            DBusMessageIter it;
            if (dbus_message_iter_init(reply, &it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRING)
                dbus_message_iter_get_basic(&it, &txt);
            snprintf(g_last_error, sizeof g_last_error, "%s%s%s", name ? name : "error",
                     txt ? ": " : "", txt ? txt : "");
            fprintf(stderr, "wifi: call failed: %s\n", g_last_error);
        }
        dbus_message_unref(reply);
    }
    dbus_pending_call_unref(pc);
}

/* Send a no-argument method call without waiting for the (possibly slow)
 * connman reply; the reply is inspected asynchronously for errors. */
static int send_async(const char *path, const char *iface, const char *method, int timeout_ms)
{
    if (!g_conn) return -1;
    DBusMessage *m = dbus_message_new_method_call(CONNMAN_BUS, path, iface, method);
    if (!m) return -1;
    DBusPendingCall *pc = NULL;
    int rc = -1;
    if (dbus_connection_send_with_reply(g_conn, m, &pc, timeout_ms) && pc) {
        dbus_pending_call_set_notify(pc, noop_reply, NULL, NULL);
        dbus_connection_flush(g_conn);
        rc = 0;
    }
    dbus_message_unref(m);
    return rc;
}

int wifi_scan(void)
{
    if (!g_conn) return -1;
    /* Scan() blocks in connman until the scan is done; fire and forget, the
     * service list updates when results land. Errors (InProgress) are ignored. */
    DBusMessage *m = dbus_message_new_method_call(CONNMAN_BUS, WIFI_TECH_PATH, CONNMAN_TECH, "Scan");
    if (!m) return -1;
    dbus_connection_send(g_conn, m, NULL);
    dbus_connection_flush(g_conn);
    dbus_message_unref(m);
    return 0;
}

int wifi_connect(const char *path, const char *passphrase)
{
    if (!g_conn || !path) return -1;
    g_last_error[0] = 0;
    copy_str(g_pending_path, sizeof g_pending_path, path);
    copy_str(g_pending_psk, sizeof g_pending_psk, passphrase ? passphrase : "");

    if (!g_agent_registered) register_agent();

    DBusMessage *m = dbus_message_new_method_call(CONNMAN_BUS, path, CONNMAN_SVC, "Connect");
    if (!m) return -1;
    DBusPendingCall *pc = NULL;
    int rc = -1;
    if (dbus_connection_send_with_reply(g_conn, m, &pc, 60000) && pc) {
        dbus_pending_call_set_notify(pc, noop_reply, NULL, NULL);
        dbus_connection_flush(g_conn);
        rc = 0;
    }
    dbus_message_unref(m);
    dbus_connection_read_write_dispatch(g_conn, 0);
    return rc;
}

int wifi_disconnect(const char *path)
{
    if (!g_conn || !path) return -1;
    g_last_error[0] = 0;
    g_pending_psk[0] = 0;
    g_pending_path[0] = 0;
    return send_async(path, CONNMAN_SVC, "Disconnect", 15000);
}

/* ---- IPv4 configuration ---- */

static void append_str_kv(DBusMessageIter *dict, const char *key, const char *val)
{
    DBusMessageIter de, var;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &de);
    dbus_message_iter_append_basic(&de, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&de, DBUS_TYPE_VARIANT, "s", &var);
    dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &val);
    dbus_message_iter_close_container(&de, &var);
    dbus_message_iter_close_container(dict, &de);
}

static int set_property_block(DBusMessage *m)
{
    DBusError err;
    dbus_error_init(&err);
    DBusMessage *r = dbus_connection_send_with_reply_and_block(g_conn, m, 5000, &err);
    if (!r) {
        set_err("SetProperty", err.message);
        dbus_error_free(&err);
        return -1;
    }
    dbus_message_unref(r);
    dbus_error_free(&err);
    return 0;
}

static int set_nameservers_dbus(const char *path, const char *dns)
{
    DBusMessage *m = dbus_message_new_method_call(CONNMAN_BUS, path, CONNMAN_SVC, "SetProperty");
    if (!m) return -1;
    DBusMessageIter it, var, arr;
    const char *pprop = "Nameservers.Configuration";
    dbus_message_iter_init_append(m, &it);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &pprop);
    dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "as", &var);
    dbus_message_iter_open_container(&var, DBUS_TYPE_ARRAY, "s", &arr);

    char tmp[80];
    copy_str(tmp, sizeof tmp, dns);
    char *save = NULL;
    for (char *tok = strtok_r(tmp, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        while (*tok == ' ') tok++;
        char *end = tok + strlen(tok);
        while (end > tok && end[-1] == ' ') *--end = 0;
        if (*tok) {
            const char *s = tok;
            dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &s);
        }
    }
    dbus_message_iter_close_container(&var, &arr);
    dbus_message_iter_close_container(&it, &var);
    int rc = set_property_block(m);
    dbus_message_unref(m);
    return rc;
}

/* ---- provisioning-file fallback for "immutable" services ---- */

#define CONNMAN_CFG_DIR "/var/lib/connman"

/* Rewrite IPv4=/Nameservers= inside the [section] whose Name= is ssid.
 * Returns 0 when the section was found and the file rewritten. */
static int rewrite_cfg(const char *file, const char *ssid, bool manual, const char *ip,
                       const char *mask, const char *gw, const char *dns)
{
    static char buf[8192], orig[8192];
    FILE *f = fopen(file, "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    if (n == 0) return -1;
    memcpy(orig, buf, n + 1);

    char *lines[256];
    int nl = 0;
    char *p = buf;
    while (*p && nl < 256) {
        lines[nl++] = p;
        char *eol = strchr(p, '\n');
        if (!eol) break;
        *eol = 0;
        p = eol + 1;
    }
    for (int i = 0; i < nl; i++) {
        size_t l = strlen(lines[i]);
        while (l && lines[i][l - 1] == '\r') lines[i][--l] = 0;
    }

    char namekey[80];
    snprintf(namekey, sizeof namekey, "Name=%s", ssid);
    int target = -1;
    for (int i = 0; i < nl && target < 0; i++) {
        if (lines[i][0] != '[') continue;
        for (int j = i + 1; j < nl && lines[j][0] != '['; j++) {
            if (!strcmp(lines[j], namekey)) { target = i; break; }
        }
    }
    if (target < 0) return -1;
    int end = target + 1;
    while (end < nl && lines[end][0] != '[') end++;

    static char out[8192];
    size_t o = 0;
    for (int i = 0; i < nl; i++) {
        /* IPv4= always gets rewritten. The Nameservers= line is only replaced
         * when a new DNS list was given: an empty field must not drop the DNS
         * servers that are already provisioned. */
        bool drop_ipv4 = i > target && i < end && !strncmp(lines[i], "IPv4=", 5);
        bool drop_dns = i > target && i < end && manual && dns && dns[0] &&
                        !strncmp(lines[i], "Nameservers=", 12);
        if (!(drop_ipv4 || drop_dns)) o += (size_t)snprintf(out + o, sizeof out - o, "%s\n", lines[i]);
        if (i == end - 1) {
            if (manual)
                o += (size_t)snprintf(out + o, sizeof out - o, "IPv4=%s/%s/%s\n", ip, mask, gw);
            if (manual && dns && dns[0])
                o += (size_t)snprintf(out + o, sizeof out - o, "Nameservers=%s\n", dns);
        }
    }
    if (o == n && !memcmp(out, orig, n)) return 0;   /* nothing to change */

    f = fopen(file, "w");
    if (!f) {
        set_err("cannot write", file);
        return -1;
    }
    size_t w = fwrite(out, 1, o, f);
    fclose(f);
    if (w != o) {
        set_err("short write", file);
        return -1;
    }
    return 0;
}

static int provision_set_ipv4(const char *ssid, bool manual, const char *ip, const char *mask,
                              const char *gw, const char *dns)
{
    DIR *d = opendir(CONNMAN_CFG_DIR);
    if (!d) {
        set_err("opendir", CONNMAN_CFG_DIR);
        return -1;
    }
    int rc = -1;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        size_t l = strlen(de->d_name);
        if (l < 8 || strcmp(de->d_name + l - 7, ".config") != 0) continue;
        char path[512];
        snprintf(path, sizeof path, "%s/%s", CONNMAN_CFG_DIR, de->d_name);
        if (rewrite_cfg(path, ssid, manual, ip, mask, gw, dns) == 0) {
            rc = 0;
            break;
        }
    }
    closedir(d);
    if (rc != 0) set_err("no provisioning entry for", ssid);
    return rc;
}

int wifi_set_ipv4(const char *path, bool manual, const char *ip, const char *mask,
                  const char *gw, const char *dns)
{
    if (!g_conn || !path) return -1;
    g_last_error[0] = 0;

    DBusMessage *m = dbus_message_new_method_call(CONNMAN_BUS, path, CONNMAN_SVC, "SetProperty");
    if (m) {
        DBusMessageIter it, var, dict;
        const char *prop = "IPv4.Configuration";
        dbus_message_iter_init_append(m, &it);
        dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &prop);
        dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "a{sv}", &var);
        dbus_message_iter_open_container(&var, DBUS_TYPE_ARRAY, "{sv}", &dict);
        append_str_kv(&dict, "Method", manual ? "manual" : "dhcp");
        if (manual) {
            append_str_kv(&dict, "Address", ip ? ip : "");
            append_str_kv(&dict, "Netmask", mask ? mask : "255.255.255.0");
            append_str_kv(&dict, "Gateway", gw ? gw : "");
        }
        dbus_message_iter_close_container(&var, &dict);
        dbus_message_iter_close_container(&it, &var);
        int rc = set_property_block(m);
        dbus_message_unref(m);
        if (rc == 0) {
            /* Nameservers live in their own property (array of strings). */
            if (manual && dns && dns[0]) return set_nameservers_dbus(path, dns);
            return 0;
        }
    }

    /* Provisioned services (the "immutable" ones coming from the config files
     * in /var/lib/connman) reject SetProperty. Fall back to editing the
     * provisioning file: connman watches that directory and re-applies the
     * settings within a second or two. */
    const wifi_net_t *net = wifi_find(path);
    if (!net || !net->ssid[0]) return -1;
    return provision_set_ipv4(net->ssid, manual, ip, mask, gw, dns);
}
