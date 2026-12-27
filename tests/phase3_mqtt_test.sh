#!/bin/bash
# Phase-3 acceptance on the board: real mosquitto (TLS :8883) as a stand-in printer,
# bambu-panel in live mode, then check state transitions and the commands it published.
cd /home/debian/bambu-panel || exit 1
sudo pkill -x bambu-panel 2>/dev/null; sleep 0.5

# broker: publish sequence every 4s and capture the panel's requests.
# Only 1s of head start: the broker publishes pushall 3s after ITS start, and the panel
# needs ~1.5s to connect+subscribe, so they must overlap.
nohup bash tests/mock_broker.sh 4 > /tmp/mock_broker.log 2>&1 < /dev/null &
sleep 1

# panel: live MQTT mode on the real LCD (fb + auto touch), auto-stop.
# Broker timeline: pushall t=3s, increments t=7/11/15/19/23/27s (HMS at 15s, paused 23s).
sudo ./bambu-panel --ip 127.0.0.1 --sn 01P00A000000000 --code test1234 -v --exit-after 38 > /tmp/bp3.log 2>&1 &
sleep 6;   sudo cat /dev/fb0 > /tmp/p3_A_printing.raw   # pushall (t=3s) has been applied
sleep 13;  sudo cat /dev/fb0 > /tmp/p3_B_hms.raw        # t=19s; HMS arrives ~t=18.5s
sleep 10;  sudo cat /dev/fb0 > /tmp/p3_C_paused.raw     # t=29s; pause arrives ~t=26.5s
sleep 12   # panel exits

echo "--- panel log ---"; grep -v "glyph dsc" /tmp/bp3.log | head -40
echo "--- broker log ---"; cat /tmp/mock_broker.log
