#!/bin/sh
# The crossplay bridge against the archive's relay and console simulator
# (an echo host). Linux; needs cc and c++.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$HERE/../../..
OUT=${TMPDIR:-/tmp}/vegaslink_bridge_test
mkdir -p "$OUT"
make -s -C "$ROOT/archive" build/xbx_sim build/vegaslink_relay
c++ -std=c++17 -O1 -pthread -I"$HERE/.." -o "$OUT/bridge_test" "$HERE/bridge_test.cpp" "$HERE/../bridge.cpp"
KEY=vegas-test SECRET=console-secret INA=192.168.1.50 PORT=31417
cd "$OUT"
"$ROOT/crossplay/build/vegaslink_relay" relay --port $PORT --key $KEY --host-secret $SECRET >/dev/null 2>&1 &
RELAY=$!
sleep 0.3
"$ROOT/crossplay/build/xbx_sim" 127.0.0.1 $PORT $KEY 555307D6 20 $SECRET $INA >/dev/null 2>&1 &
SIM=$!
trap 'kill $RELAY $SIM 2>/dev/null' EXIT
VEGAS_BRIDGE=1 VEGAS_BRIDGE_ADDRESS=127.0.0.1:$PORT VEGAS_BRIDGE_KEY=$KEY "$OUT/bridge_test" $INA
