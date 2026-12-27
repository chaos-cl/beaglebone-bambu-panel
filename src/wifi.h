/* wifi.h - spoken to connman over the system D-Bus bus.
 *
 * The board runs connman (with wpa_supplicant under it) for the r8188eu USB
 * adapter. Everything the UI needs - visible networks with signal strength and
 * security, connecting with a passphrase, disconnecting, DHCP vs static IPv4 -
 * is available on connman's D-Bus API, so this module just wraps that API for
 * the panel. All calls are non-blocking except wifi_set_ipv4().
 */
#ifndef WIFI_H
#define WIFI_H

#include <stdbool.h>
#include <stddef.h>

#define WIFI_MAX_NETS 16

typedef enum {
    WIFI_SEC_OPEN = 0,
    WIFI_SEC_WEP,
    WIFI_SEC_PSK,
} wifi_sec_t;

typedef struct {
    char       path[152];       /* connman service object path */
    char       ssid[64];        /* Name */
    int        strength;        /* 0..100 */
    wifi_sec_t sec;
    bool       favorite;        /* passphrase known to connman */
    bool       connected;       /* state ready or online */
    char       state[16];       /* idle/association/configuration/ready/online/failure/disconnect */
    char       error[32];       /* connman Error code when state=failure */

    char       ip[16];          /* live IPv4 address (empty when down) */
    char       dns[64];         /* active Nameservers, comma separated */
    char       cfg_method[10];  /* IPv4.Configuration.Method: dhcp / manual / ... */
    char       cfg_ip[16];
    char       cfg_mask[16];
    char       cfg_gw[16];
    char       cfg_dns[64];     /* Nameservers.Configuration, comma separated */
} wifi_net_t;

/* Connect to the system bus and register the connman agent. 0 on success. */
int  wifi_init(void);
void wifi_deinit(void);

/* Pull the service list into a small cache. Returns number of wifi networks or
 * -1 on error (wifi_last_error() has details). */
int  wifi_refresh(void);

/* Cached list, sorted: connected first, then saved, then by signal strength. */
const wifi_net_t *wifi_nets(int *count);
const wifi_net_t *wifi_find(const char *path);

/* Ask connman to scan. Non-blocking; results arrive with later refreshes. */
int  wifi_scan(void);

/* Connect / disconnect. Non-blocking: watch the State via wifi_refresh(). */
int  wifi_connect(const char *path, const char *passphrase);
int  wifi_disconnect(const char *path);

/* Switch a service between DHCP and static IPv4, then optionally set DNS.
 * dns is a comma separated list and may be NULL/empty. Blocking (a few 100ms).
 * Returns 0 on success, -1 with wifi_last_error() set otherwise. */
int  wifi_set_ipv4(const char *path, bool manual, const char *ip, const char *mask,
                   const char *gw, const char *dns);

/* Serve pending D-Bus traffic (the connman agent's RequestInput etc.).
 * Call from the UI loop every ~100 ms. */
void wifi_pump(void);

/* Asynchronous connect/disconnect outcome, e.g. "net.connman.Error.Failed".
 * Empty while nothing failed. Cleared by the next connect/disconnect call. */
const char *wifi_last_error(void);

#endif /* WIFI_H */
