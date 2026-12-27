#!/bin/bash
# Touch debug: inject taps at known points with -v logging of every touch sample.
cd /home/debian/bambu-panel || exit 1
sudo pkill -x bambu-panel 2>/dev/null; sleep 0.5
sudo modprobe uinput 2>/dev/null
sudo python3 tests/uinput_tap.py 8:458,16 11:450,30 14:82,250 17:240,250 20:164,179 23:240,250 26:308,179 29:458,16 > /tmp/tapdev.txt 2>&1 &
TAP=$!
sleep 1.5
EVENT=$(head -1 /tmp/tapdev.txt); echo "virtual touch: $EVENT"
sudo ./bambu-panel --mock -v --evdev "$EVENT" > /tmp/bp.log 2>&1 &
sleep 33
sudo cat /dev/fb0 > /tmp/shot_A_printing.raw
sudo pkill -x bambu-panel; sleep 1; wait $TAP 2>/dev/null
echo "--- app log ---"; grep -v "glyph dsc" /tmp/bp.log
