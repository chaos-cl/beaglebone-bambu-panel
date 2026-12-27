#!/bin/bash
# Local TLS MQTT broker that stands in for an A1 mini (user bblp, access code "test1234")
# and publishes a sequence of incremental reports. Intended to run on the board itself:
#
#   sudo ./bambu-panel --ip 127.0.0.1 --sn 01P00A000000000 --code test1234 &
#   tests/mock_broker.sh [SECONDS_BETWEEN_MESSAGES=4]
#
# Everything the panel publishes to device/<sn>/request is echoed at the end, so tapping
# Pause / Stop / lamp shows up as the exact JSON the printer would receive.
set -u
DIR=/tmp/bambu-mock-broker
SN=01P00A000000000
CODE=test1234
PORT=8883
PAUSE=${1:-4}
HERE=$(cd "$(dirname "$0")" && pwd)

# The broker daemon lives in /usr/sbin on Debian, which is not in a normal user's PATH.
MOSQ=$(command -v mosquitto || echo /usr/sbin/mosquitto)
[ -x "$MOSQ" ] || { echo "mosquitto not installed (apt install mosquitto mosquitto-clients)"; exit 1; }
mkdir -p "$DIR" && cd "$DIR"
if [ ! -f ca.crt ]; then
    openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -keyout ca.key -out ca.crt \
        -days 30 -set_serial 1 -subj '/CN=bambu-mock' -addext 'basicConstraints=critical,CA:TRUE' >/dev/null 2>&1
fi
# always (re)create the password file: it may be missing on reruns
# (mosquitto_passwd 1.5's -b mode mis-parses arguments, so feed it interactively)
rm -f pw
printf '%s\n%s\n' "$CODE" "$CODE" | mosquitto_passwd -c pw bblp || { echo "mosquitto_passwd failed"; exit 1; }
cat > mosq.conf <<EOF
listener $PORT 127.0.0.1
allow_anonymous false
password_file $DIR/pw
cafile $DIR/ca.crt
certfile $DIR/ca.crt
keyfile $DIR/ca.key
persistence false
log_type all
EOF
pkill -f "mosq.conf" 2>/dev/null; sleep 0.5
: > requests.log
# run in the foreground of this script with -v so every received PUBLISH is logged
# (-d would send the logs to syslog where this test cannot see them)
"$MOSQ" -c mosq.conf -v > broker.log 2>&1 &
BROKER_PID=$!
sleep 1
grep -q "Opening ipv4 listen socket" broker.log || { echo "broker failed to start:"; cat broker.log; exit 1; }

TLS="--cafile $DIR/ca.crt --insecure"
PUB="mosquitto_pub -h 127.0.0.1 -p $PORT -u bblp -P $CODE $TLS -q 0"
T="device/$SN/report"
echo "broker up on 127.0.0.1:$PORT; publishing report sequence"
sleep 3
$PUB -t "$T" -f "$HERE/sample_pushall.json" && echo "  pushall (full state)"
sleep "$PAUSE"
$PUB -t "$T" -m '{"print":{"mc_percent":43,"mc_remaining_time":82,"layer_num":129,"nozzle_temper":211.2}}' && echo "  incremental: percent/layer/temp"
sleep "$PAUSE"
$PUB -t "$T" -m '{"print":{"lights_report":[{"node":"chamber_light","mode":"off"}]}}' && echo "  incremental: lights off"
sleep "$PAUSE"
$PUB -t "$T" -m '{"print":{"msg":[{"module":7,"num":4,"level":2,"code":"0700-4000"}]}}' && echo "  HMS alarm on"
sleep "$PAUSE"
$PUB -t "$T" -m '{"print":{"msg":[]}}' && echo "  HMS cleared"
sleep "$PAUSE"
$PUB -t "$T" -m '{"print":{"gcode_state":"PAUSE"}}' && echo "  paused"
sleep "$PAUSE"
$PUB -t "$T" -m '{"print":{"gcode_state":"RUNNING"}}' && echo "  resumed"
sleep "$PAUSE"

echo "--- commands the panel published (from broker log) ---"
grep -E "Received PUBLISH" broker.log | sed 's/^.*Received PUBLISH from /  /'
kill $BROKER_PID 2>/dev/null
pkill -f "mosq.conf" 2>/dev/null
echo "broker stopped"
