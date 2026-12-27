#!/bin/bash
# Probe whether a Bambu printer accepts LAN-direct MQTT/FTPS while running in cloud
# mode (LAN Only switch OFF). Credentials come from the command line, never hard-coded:
#   ./cloud_mode_probe.sh <printer_ip> <serial_number> <access_code>
IP=${1:?usage: $0 <printer_ip> <serial> <access_code>}
SN=${2:?}
CODE=${3:?}
CA=/etc/ssl/certs/ca-certificates.crt
[ -f "$CA" ] || CA=/tmp/bambu-mock-broker/ca.crt

echo "== 1) MQTT 8883, user bblp, access_code auth, insecure TLS =="
timeout 12 mosquitto_sub -h $IP -p 8883 -u bblp -P "$CODE" --cafile "$CA" --insecure \
    -t "device/$SN/report" -C 1 -v > /tmp/cloud_sub.out 2>&1 &
SUB=$!
sleep 2
if mosquitto_pub -h $IP -p 8883 -u bblp -P "$CODE" --cafile "$CA" --insecure \
       -t "device/$SN/request" -m '{"pushing":{"sequence_id":"999","command":"pushall"}}' 2>/tmp/pub_err; then
    echo "publish: OK (credentials accepted)"
else
    echo "publish FAILED:"; cat /tmp/pub_err
fi
sleep 8
kill $SUB 2>/dev/null
echo "--- report received (first 300 bytes) ---"
head -c 300 /tmp/cloud_sub.out; echo
[ -s /tmp/cloud_sub.out ] && echo "RESULT: LAN-DIRECT WORKS IN CLOUD MODE" || echo "RESULT: no report / connection refused"

echo
echo "== 2) FTPS 990 (thumbnail channel) =="
timeout 15 curl -sS -k -u bblp:"$CODE" ftps://$IP:990/ 2>&1 | head -6
