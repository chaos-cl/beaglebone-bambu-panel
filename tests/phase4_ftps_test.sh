#!/bin/bash
# Phase-4 acceptance: FTPS thumbnail end-to-end. A stand-in "printer" serves a .3mf over
# implicit TLS on :990; the mock MQTT broker tells the panel to print 3D_Benchy.3mf, whose
# thumbnail the panel must fetch, decode and show — all on the real LCD.
cd /home/debian/bambu-panel || exit 1
sudo pkill -f mock_ftps_server 2>/dev/null; sudo pkill -x bambu-panel 2>/dev/null; sleep 0.5

mkdir -p /tmp/ftproot/Metadata
python3 tests/make_test_3mf.py /tmp/ftproot/3D_Benchy.3mf 512
sudo -b python3 tests/mock_ftps_server.py /tmp/ftproot /tmp/bambu-mock-broker/ca.crt /tmp/bambu-mock-broker/ca.key 990 > /tmp/ftps.log 2>&1
echo "--- plain curl sanity check over implicit FTPS (server needs a moment on the slow ARM cpu) ---"
curl -sS -k -u bblp:test1234 -m 30 --retry 4 --retry-delay 1 --retry-connrefused ftps://127.0.0.1:990/3D_Benchy.3mf -o /tmp/curl_test.3mf && cmp /tmp/curl_test.3mf /tmp/ftproot/3D_Benchy.3mf && echo "curl download OK ($(stat -c %s /tmp/curl_test.3mf) bytes)"

echo "--- broker ---"
nohup bash tests/mock_broker.sh 6 > /tmp/mock_broker4.log 2>&1 < /dev/null &
sleep 3

echo "--- panel (live MQTT + FTPS) ---"
sudo ./bambu-panel --ip 127.0.0.1 --sn 01P00A000000000 --code test1234 --exit-after 30 > /tmp/bp4.log 2>&1 &
sleep 12;  sudo cat /dev/fb0 > /tmp/p4_A_thumb.raw
sleep 10;  sudo cat /dev/fb0 > /tmp/p4_B_done.raw
sleep 12   # exit

echo "--- panel log ---"; grep -v "glyph dsc" /tmp/bp4.log | head -30
echo "--- ftps server log ---"; head -2 /tmp/ftps.log
echo "--- broker log (requests) ---"; grep -A8 "requests" /tmp/mock_broker4.log | head -12
ls -l /tmp/bambu_plate.png 2>/dev/null
