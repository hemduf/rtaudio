#!/bin/sh
# Checks what RtAudio does when a PulseAudio device is gone, without a sound
# card: a server of its own gets null sinks, and loses them.
#
# usage: pulselost.sh <path of the devicelost program> [path of streamstops]
#                     [path of pulsestall]

set -u
program=$1
stops=${2:-}
stall=${3:-}
work=$(mktemp -d)
export XDG_RUNTIME_DIR="$work" PULSE_RUNTIME_PATH="$work/pulse" HOME="$work"
unset PULSE_SERVER
failures=0

start_server() {
  pulseaudio -n --daemonize=yes --log-level=error --exit-idle-time=-1 --disable-shm=yes \
    --load=module-native-protocol-unix --load=module-rescue-streams "$@" || exit 2
}
stop_server() { pulseaudio --kill 2>/dev/null; while pulseaudio --check 2>/dev/null; do sleep 0.1; done; }
trap 'stop_server; rm -rf "$work"' EXIT

add_device() {
  pactl load-module module-null-sink sink_name=lost sink_properties=device.description=lost
}

# run_case <title> <uid> <output|input> <mode> <command that removes the device>
run_case() {
  echo "== $1"
  "$program" "$2" "$3" "$4" 10 > "$work/log" 2>&1 &
  pid=$!
  i=0
  while ! grep -q '^ready' "$work/log" && kill -0 $pid 2>/dev/null && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
  eval "$5"
  if ! wait $pid; then failures=$((failures + 1)); echo "FAILED: $1"; fi
  sed 's/^/   /' "$work/log"
}

start_server --load="module-null-sink sink_name=other sink_properties=device.description=other"
for mode in running stopped; do
  module=$(add_device)
  run_case "output, $mode, the server moves the stream" lost output $mode "pactl unload-module $module"
  module=$(add_device)
  run_case "input, $mode, the server moves the stream" lost.monitor input $mode "pactl unload-module $module"
done
stop_server

start_server
for mode in running stopped; do
  module=$(add_device)
  run_case "output, $mode, no other device" lost output $mode "pactl unload-module $module"
done
for mode in running stopped; do
  add_device > /dev/null
  run_case "output, $mode, the server ends" lost output $mode "stop_server"
  start_server
done

if [ -n "$stops" ]; then
  echo "== stops"
  add_device > /dev/null
  "$stops" pulse 10 lost lost.monitor || failures=$((failures + 1))
fi

if [ -n "$stall" ]; then
  echo "== a server that gives no answer"
  add_device > /dev/null
  "$stall" "$(cat "$PULSE_RUNTIME_PATH/pid")" lost lost.monitor || failures=$((failures + 1))
fi

[ $failures -eq 0 ] && echo passed || echo "$failures failed"
[ $failures -eq 0 ]
