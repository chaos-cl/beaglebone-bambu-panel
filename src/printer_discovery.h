#ifndef PRINTER_DISCOVERY_H
#define PRINTER_DISCOVERY_H
/* SSDP discovery of Bambu Lab printers on the local network.
 *
 * The printers answer SSDP M-SEARCH multicast on 239.255.255.250:2021 (some models
 * also on 1990) with ST "urn:bambulab-com:device:3dprinter:1". The LOCATION header
 * carries the printer's IP and the USN carries its serial number:
 *   USN: uuid:0300AA6A1900985::     (older firmware: just the serial)
 *
 * Copied in spirit from PrintDeck's bambu_discovery, rewritten for POSIX sockets. */
#include <stddef.h>

typedef struct {
    char ip[64];
    char sn[64];
} bp_discovered_t;

/* Send M-SEARCH and collect answers for timeout_ms.
 * Returns the number of printers found (0 if none answered). */
int bp_discover(bp_discovered_t *out, int max, int timeout_ms);

/* Convenience: find the printer whose serial number matches `sn`.
 * Returns 0 and fills ip when found. */
int bp_discover_ip_for_sn(const char *sn, char *ip, size_t ipcap);

#endif /* PRINTER_DISCOVERY_H */
