/* SSDP discovery of Bambu Lab printers (POSIX sockets). See printer_discovery.h. */
#include "printer_discovery.h"
#include "state.h"      /* g_running */
#include "log.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define SSDP_MCAST   "239.255.255.250"
#define SSDP_PORTS_A 1990   /* some firmwares listen here */
#define SSDP_PORTS_B 2021   /* the usual one */
#define RESP_BUF     2048

static const char MSEARCH_TEMPLATE[] =
    "M-SEARCH * HTTP/1.1\r\n"
    "HOST: " SSDP_MCAST ":%d\r\n"
    "MAN: \"ssdp:discover\"\r\n"
    "MX: 2\r\n"
    "ST: urn:bambulab-com:device:3dprinter:1\r\n"
    "USER-AGENT: bambu-panel/1.0\r\n\r\n";

static void trim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\r' || s[n - 1] == '\n' || s[n - 1] == ' ')) s[--n] = 0;
    char *p = s;
    while (*p == ' ') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
}

/* USN: "uuid:<serial>::" / "uuid:<serial>" / plain "<serial>::" */
static void sn_from_usn(const char *usn, char *out, size_t cap)
{
    const char *s = usn ? strstr(usn, "uuid:") : NULL;
    s = s ? s + 5 : usn;
    if (!s) { out[0] = 0; return; }
    snprintf(out, cap, "%s", s);
    char *cut = strstr(out, "::");
    if (cut) *cut = 0;
    trim(out);
}

/* Pull header values out of an SSDP response packet. */
static void parse_response(const char *pkt, char *ip, size_t ipcap, char *sn, size_t sncap)
{
    ip[0] = sn[0] = 0;
    const char *line = pkt;
    while (line && *line) {
        const char *eol = strstr(line, "\r\n");
        if (strncasecmp(line, "LOCATION:", 9) == 0) {
            /* LOCATION: http://192.168.1.100:port/... */
            const char *url = line + 9;
            const char *host = strstr(url, "//");
            if (host) {
                host += 2;
                size_t n = 0;
                while (host[n] && host[n] != ':' && host[n] != '/' && n < ipcap - 1) n++;
                memcpy(ip, host, n);
                ip[n] = 0;
            }
        } else if (strncasecmp(line, "USN:", 4) == 0) {
            sn_from_usn(line + 4, sn, sncap);
        }
        line = eol ? eol + 2 : NULL;
    }
}

static int discover_once(int port, bp_discovered_t *out, int max, int timeout_ms, int *found)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;

    struct timeval tv = { .tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons((unsigned short)port);
    dst.sin_addr.s_addr = inet_addr(SSDP_MCAST);

    char req[256];
    int reqlen = snprintf(req, sizeof req, MSEARCH_TEMPLATE, port);
    if (sendto(s, req, (size_t)reqlen, 0, (struct sockaddr *)&dst, sizeof dst) < 0) {
        close(s);
        return -1;
    }

    char buf[RESP_BUF];
    struct sockaddr_in src;
    socklen_t srclen = sizeof src;
    while (g_running && *found < max) {
        ssize_t n = recvfrom(s, buf, sizeof buf - 1, 0, (struct sockaddr *)&src, &srclen);
        if (n <= 0) break;                      /* timeout -> done */
        buf[n] = 0;
        char ip[64], sn[64];
        parse_response(buf, ip, sizeof ip, sn, sizeof sn);
        if (!ip[0]) snprintf(ip, sizeof ip, "%s", inet_ntoa(src.sin_addr));
        if (!sn[0]) continue;
        /* de-duplicate by serial */
        int dup = 0;
        for (int i = 0; i < *found; i++)
            if (strcmp(out[i].sn, sn) == 0) { dup = 1; break; }
        if (dup) continue;
        snprintf(out[*found].ip, sizeof out[*found].ip, "%s", ip);
        snprintf(out[*found].sn, sizeof out[*found].sn, "%s", sn);
        LOGI("discovery: found printer %s at %s", sn, ip);
        (*found)++;
    }
    close(s);
    return 0;
}

int bp_discover(bp_discovered_t *out, int max, int timeout_ms)
{
    int found = 0;
    if (discover_once(SSDP_PORTS_B, out, max, timeout_ms, &found) != 0 && errno != 0)
        LOGW("discovery: send/listen failed (%s)", strerror(errno));
    if (found == 0 && g_running)
        discover_once(SSDP_PORTS_A, out, max, timeout_ms / 2, &found);
    return found;
}

int bp_discover_ip_for_sn(const char *sn, char *ip, size_t ipcap)
{
    bp_discovered_t list[8];
    int n = bp_discover(list, 8, 4000);
    for (int i = 0; i < n; i++) {
        if (strcasecmp(list[i].sn, sn) == 0) {
            snprintf(ip, ipcap, "%s", list[i].ip);
            LOGI("discovery: %s resolved to %s", sn, ip);
            return 0;
        }
    }
    LOGW("discovery: no printer with SN %s answered (%d found)", sn, n);
    return -1;
}
