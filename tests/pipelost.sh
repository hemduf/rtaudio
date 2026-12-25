#!/bin/bash
# Checks what RtAudio does when a PipeWire device is gone, without a sound
# card: a server of its own gets a device from pipedevice.c, and loses it.
# Needs pipewire, wireplumber, cc, pkg-config and python3, and must run in
# "dbus-run-session --".
#
# usage: pipelost.sh <path of the devicelost program> [path of streamstops]

program=$1
stops=${2:-}
here=$(cd "$(dirname "$0")" && pwd)
export XDG_RUNTIME_DIR=$(mktemp -d)
chmod 700 "$XDG_RUNTIME_DIR"
work=$XDG_RUNTIME_DIR
failures=0

cc -o "$work/device" "$here/pipedevice.c" $(pkg-config --cflags --libs libpipewire-0.3) || exit 2
pipewire > "$work/pipewire.log" 2>&1 & server=$!
sleep 1
wireplumber > "$work/wireplumber.log" 2>&1 & manager=$!
sleep 3
trap 'kill $server $manager $device 2> /dev/null; rm -rf "$work"' EXIT

plug() {
  mkfifo "$work/plug"
  "$work/device" < "$work/plug" > "$work/id" & device=$!
  exec 3> "$work/plug"
  for i in $(seq 50); do [ -s "$work/id" ] && break; sleep 0.1; done
  pw-cli create-node adapter "{ factory.name=support.null-audio-sink node.name=lost.sink media.class=Audio/Sink object.linger=true audio.position=[FL FR] device.id=$(cat "$work/id") }" > /dev/null
  sleep 1
}

unplug() {
  node=$(pw-dump | python3 -c 'import json, sys
for o in json.load(sys.stdin):
  if ((o.get("info") or {}).get("props") or {}).get("node.name") == "lost.sink": print(o["id"])')
  [ -n "$node" ] && pw-cli destroy $node
  echo >&3
  exec 3>&-
  wait $device 2> /dev/null
  rm -f "$work/plug" "$work/id"
}

# removes the device, and lets something else get its number.
unplug_reuse() {
  id=$(cat "$work/id")
  unplug
  for i in $(seq 8); do
    pw-cli create-node adapter "{ factory.name=support.null-audio-sink node.name=other.$i media.class=Audio/Sink object.linger=true audio.position=[FL FR] }" > /dev/null
  done
  sleep 0.5
  type=$(pw-dump | python3 -c 'import json, sys
for o in json.load(sys.stdin):
  if o["id"] == int(sys.argv[1]): print(o["type"])' "$id")
  echo "   number $id is now: $type"
  [ -n "$type" ] || { failures=$((failures + 1)); echo "FAILED: the number was not used again"; }
}

# run_case <mode> <function that removes the device>
run_case() {
  echo "== output, $1, $2"
  plug
  mkfifo "$work/line"
  timeout 20 "$program" fake.device output $1 8 < "$work/line" > "$work/log" 2>&1 3>&- & pid=$!
  exec 4> "$work/line"
  for i in $(seq 80); do grep -q '^ready' "$work/log" && break; kill -0 $pid 2> /dev/null || break; sleep 0.1; done
  $2
  sleep 0.5
  echo >&4 2> /dev/null
  exec 4>&-
  if ! wait $pid; then failures=$((failures + 1)); echo "FAILED"; fi
  sed 's/^/   /' "$work/log"
  rm -f "$work/line"
}

stop_server() { kill $server; }

trap '' PIPE
run_case running unplug
run_case restart unplug
run_case start unplug
run_case start unplug_reuse
if [ -n "$stops" ]; then
  echo "== stops"
  plug
  "$stops" pipe 10 fake.device 3>&- || failures=$((failures + 1))
  unplug
fi
run_case running stop_server

[ $failures -eq 0 ] && echo passed || echo "$failures failed"
[ $failures -eq 0 ]
