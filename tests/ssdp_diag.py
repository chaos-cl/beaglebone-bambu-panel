#!/usr/bin/env python3
"""SSDP diagnosis: listen for NOTIFY (1900) while sending M-SEARCH to 1990/2021."""
import select
import socket
import time

MSEARCH = ("M-SEARCH * HTTP/1.1\r\n"
           "HOST: 239.255.255.250:%d\r\n"
           'MAN: "ssdp:discover"\r\n'
           "MX: 2\r\n"
           "ST: urn:bambulab-com:device:3dprinter:1\r\n"
           "USER-AGENT: bambu-panel/1.0\r\n\r\n")

listen = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
listen.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
listen.bind(("239.255.255.250", 1900))
listen.settimeout(0)

tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
tx.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 2)

end = time.time() + 8
sent = set()
last = 0
while time.time() < end:
    now = time.time()
    if now - last > 2.5:
        for port in (2021, 1990):
            tx.sendto((MSEARCH % port).encode(), ("239.255.255.250", port))
            print("sent M-SEARCH -> 239.255.255.250:%d" % port)
        sent.add(port)
        last = now
    r, _, _ = select.select([listen, tx], [], [], 0.3)
    for s in r:
        try:
            data, src = s.recvfrom(2048)
        except OSError:
            continue
        first = data.decode("latin1", "replace").split("\r\n")[0][:110]
        print("recv from %-15s: %s" % (src[0], first))
print("done")
