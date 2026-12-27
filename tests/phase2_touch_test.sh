#!/bin/bash
# Phase-2 acceptance on the real panel: run --mock, inject touches through uinput, grab
# framebuffer screenshots at known moments, then print the app log.
cd /home/debian/bambu-panel || exit 1
sudo pkill -x bambu-panel 2>/dev/null; sleep 0.5
sudo modprobe uinput 2>/dev/null
#            lamp      pause     resume    stop      cancel    details   refresh   stop      confirm
sudo python3 tests/uinput_tap.py 14:458,16 18:82,250 22:82,250 24:240,250 28:164,179 30:398,250 34:338,208 40:240,250 42:308,179 > /tmp/tapdev.txt 2>&1 &
TAP=$!
sleep 1.5
EVENT=$(head -1 /tmp/tapdev.txt); echo "virtual touch: $EVENT"
rm -f /tmp/shot_*.raw
sudo ./bambu-panel --mock --evdev "$EVENT" > /tmp/bp.log 2>&1 &
sleep 10.5; sudo cat /dev/fb0 > /tmp/shot_A_printing.raw
sleep 4;    sudo cat /dev/fb0 > /tmp/shot_B_lamp.raw
sleep 4;    sudo cat /dev/fb0 > /tmp/shot_C_paused.raw
sleep 6;    sudo cat /dev/fb0 > /tmp/shot_D_confirm.raw
sleep 6;    sudo cat /dev/fb0 > /tmp/shot_E_details.raw
sleep 6;    sudo cat /dev/fb0 > /tmp/shot_G_hms.raw
sleep 6;    sudo cat /dev/fb0 > /tmp/shot_H_idle.raw
sleep 8;    sudo cat /dev/fb0 > /tmp/shot_I_job2.raw
sudo pkill -x bambu-panel; sleep 1; wait $TAP 2>/dev/null
ls -l /tmp/shot_*.raw | awk '{print $5, $9}'
echo "--- app log ---"; cat /tmp/bp.log
