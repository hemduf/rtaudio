#!/bin/bash
# Checks what RtAudio does when a PipeWire device is gone, without a sound
# card: a server of its own gets a device from pipedevice.c, and loses it, or
# only its sink or its source. The stream must then be closed, and must never
# have been connected to another device.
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
start_server() {
  pipewire > "$work/pipewire.log" 2>&1 & server=$!
  sleep 1
  wireplumber > "$work/wireplumber.log" 2>&1 & manager=$!
  sleep 3
  # where a stream would go that has lost its device.
  create other.sink Audio/Sink
  other=$(create_source other.source)
}
trap 'kill $server $manager $device $source $other 2> /dev/null; rm -rf "$work"' EXIT
python3 -c 'import sys, wave
w = wave.open(sys.argv[1], "wb"); w.setnchannels(2); w.setsampwidth(2); w.setframerate(48000); w.writeframes(bytes(4 * 48000))' "$work/second.wav"

plug() {
  mkfifo "$work/plug"
  "$work/device" < "$work/plug" > "$work/id" & device=$!
  exec 3> "$work/plug"
  for i in $(seq 50); do [ -s "$work/id" ] && break; sleep 0.1; done
  create lost.sink Audio/Sink "device.id=$(cat "$work/id")"
  source=$(create_source lost.source "device.id=$(cat "$work/id")")
  sleep 1
}

# create <name> <class> [more properties]
create() {
  pw-cli create-node adapter "{ factory.name=support.null-audio-sink node.name=$1 media.class=$2 object.linger=true audio.position=[FL FR] ${3:-} }" > /dev/null
}

# create_source <name> [more properties]: prints the process that has it
create_source() {
  pw-loopback --capture-props="{ node.name=$1.in stream.capture.sink=true target.object=other.sink }" \
    --playback-props="{ node.name=$1 media.class=Audio/Source audio.position=[FL FR] ${2:-} }" > /dev/null 2>&1 3>&- 4>&- &
  echo $!
}

# value <name of a node> <key>: "id", or one of its properties
# pw-dump can print more than one list when something changes meanwhile.
value() {
  pw-dump | python3 -c 'import json, sys
text, place = sys.stdin.read().strip(), 0
while place < len(text):
  objects, place = json.JSONDecoder().raw_decode(text, place)
  while place < len(text) and text[place].isspace(): place += 1
  for o in objects:
    p = (o.get("info") or {}).get("props") or {}
    if p.get("node.name") == sys.argv[1]: print(o["id"] if sys.argv[2] == "id" else p[sys.argv[2]])' "$1" "$2" | head -1
}

remove() {
  node=$(value $1 id)
  [ -n "$node" ] && pw-cli destroy $node
}
remove_sink() { remove lost.sink; }
remove_source() { kill $source 2> /dev/null; }

# another program asks for another device for the stream.
move() {
  stream=$(value devicelost id)
  serial=$(value other.sink object.serial)
  [ -n "$stream" ] && [ -n "$serial" ] || fail "the stream or the other device was not found"
  pw-metadata "$stream" target.object "$serial" Spa:Id | grep -q "target.object" || fail "the wish was not taken"
  sleep 1.5
  remove_sink
}

fail() { failures=$((failures + 1)); echo "FAILED: $1"; }
healthy() { ! grep -q "error callback" "$work/log" || fail "a loss was reported, but the stream was fine"; }

# link [-d] <sink>: connects the stream to the sink, or takes that away
link() {
  undo=; [ "$1" = -d ] && { undo=-d; shift; }
  for c in FL FR; do timeout 2 pw-link $undo devicelost:output_$c $1:playback_$c || fail "pw-link $undo $1"; done
}

# a patchbay takes away the connection, or makes another one instead.
unlink() { link -d lost.sink; }
# while the stream is stopped, that is no loss. After the start it is one.
unlink_stopped() {
  link -d lost.sink
  sleep 5
  healthy
  echo >&4
  sleep 5
  grep -q "error callback, type 5" "$work/log" || fail "the loss was not reported after the start"
}
patch() { link -d lost.sink; link other.sink; }

# another connection that comes and goes is no loss. The stream stays.
extra() { link other.sink; sleep 3.5; link -d other.sink; sleep 3.5; healthy; remove_sink; }

# the session manager puts a filter between the stream and the sink. The sink
# stays when the filter ends, but the stream has no connection any more.
add_filter() {
  pw-loopback --capture-props='{ node.name=smart.sink media.class=Audio/Sink audio.position=[FL FR] filter.smart=true filter.smart.name=test filter.smart.target={ node.name=lost.sink } }' \
    --playback-props='{ node.name=smart.out node.passive=true audio.position=[FL FR] }' > /dev/null 2>&1 3>&- & filter=$!
  # a program that listens to the stream from its beginning is not its device.
  pw-cat -r --target 0 -P '{ node.name=listener }' /dev/null --raw > /dev/null 2>&1 3>&- & listener=$!
  sleep 1.5
}
remove_filter() {
  for c in FL FR; do timeout 2 pw-link devicelost:output_$c listener:input_$c; done
  sleep 1
  kill $filter; wait $filter 2> /dev/null
  sleep 5
  grep -q "error callback, type 5" "$work/log" || fail "the loss was not reported"
  kill $listener; wait $listener 2> /dev/null
}

# a new session manager connects the stream again.
restart_manager() {
  kill $manager; wait $manager 2> /dev/null
  wireplumber >> "$work/wireplumber.log" 2>&1 3>&- 4>&- & manager=$!
  sleep 6
  healthy
  timeout 2 pw-link -l | grep -q -- "|<- devicelost:output_FL" || fail "the stream was not connected again"
  remove_sink
}

# the same while the stream is stopped. That is no loss, and it runs again then.
restart_manager_stopped() {
  kill $manager; wait $manager 2> /dev/null
  sleep 5
  wireplumber >> "$work/wireplumber.log" 2>&1 3>&- 4>&- & manager=$!
  sleep 6
  healthy
  echo runs >&4
  sleep 5
  healthy
  timeout 2 pw-link -l | grep -q -- "|<- devicelost:output_FL" || fail "the stream was not connected again"
  remove_sink
}

# prints what the streams of the program were connected to, from pw-dump -m.
cat > "$work/peers.py" <<'END'
import json, sys
text, place, names, peers = open(sys.argv[1]).read(), 0, {}, set()
links = {}
while True:
  while place < len(text) and text[place].isspace(): place += 1
  try: objects, place = json.JSONDecoder().raw_decode(text, place)
  except ValueError: break
  for o in objects:
    info = o.get("info") or {}
    if (info.get("props") or {}).get("node.name"): names[o["id"]] = info["props"]["node.name"]
  for o in objects:
    info = o.get("info") or {}
    if "output-node-id" in info: links[o["id"]] = (info["output-node-id"], info["input-node-id"])
  for a, b in links.values():
    a, b = names.get(a, "?"), names.get(b, "?")
    if a == "devicelost": peers.add(b)
    if b == "devicelost": peers.add(a)
  links = {}
print(" ".join(sorted(peers)))
END

unplug() {
  remove_sink
  remove_source
  echo >&3
  exec 3>&-
  wait $device 2> /dev/null
  rm -f "$work/plug" "$work/id"
}

# removes the device, and lets something else get its number.
unplug_reuse() {
  id=$(value lost.sink id)
  unplug
  for i in $(seq 12); do create other.$i Audio/Sink; done
  sleep 0.5
  type=$(pw-dump | python3 -c 'import json, sys
text, place = sys.stdin.read().strip(), 0
while place < len(text):
  objects, place = json.JSONDecoder().raw_decode(text, place)
  while place < len(text) and text[place].isspace(): place += 1
  for o in objects:
    if o["id"] == int(sys.argv[1]) and o.get("type"): print(o["type"])' "$id" | tail -1)
  echo "   number $id is now: $type"
  [ -n "$type" ] || { failures=$((failures + 1)); echo "FAILED: the number was not used again"; }
}

# run_case <direction> <mode> <function that removes the device>
run_case() {
  echo "== $1, $2, $3"
  plug
  [ $3 = remove_filter ] && add_filter
  pw-dump -m > "$work/dump" 2> /dev/null 3>&- & monitor=$!
  uid=lost.sink
  [ $1 = input ] && uid=lost.source
  mkfifo "$work/line"
  timeout 40 "$program" $uid $1 $2 12 lost.source < "$work/line" > "$work/log" 2>&1 3>&- & pid=$!
  exec 4> "$work/line"
  for i in $(seq 80); do grep -q '^ready' "$work/log" && break; kill -0 $pid 2> /dev/null || break; sleep 0.1; done
  $3
  sleep 0.5
  echo >&4 2> /dev/null
  exec 4>&-
  if ! wait $pid; then failures=$((failures + 1)); echo "FAILED"; fi
  sed 's/^/   /' "$work/log"
  kill $monitor 2> /dev/null
  wait $monitor 2> /dev/null
  peers=$(python3 "$work/peers.py" "$work/dump")
  echo "   was connected to: ${peers:-nothing}"
  for peer in $peers; do
    case $3:$peer in *:lost.*|patch:other.sink|extra:other.sink|remove_filter:smart.sink|remove_filter:listener) ;; *) failures=$((failures + 1)); echo "FAILED: connected to another device" ;; esac
  done
  # a stream that ran must have been seen, or this proves nothing.
  case "$2:$peers" in running:*lost*|running:*smart.sink*|restart:*lost*|ended:*lost*|stops:*lost*|closes:*lost*|start:*|open:*) ;; *) failures=$((failures + 1)); echo "FAILED: no connection was seen" ;; esac
  case "$1:$2:$peers" in duplex:open:*|duplex:*lost.sink*lost.source*) ;; duplex:*) fail "a direction was not connected" ;; esac
  rm -f "$work/line"
  # the parts that are still there
  case $3 in unplug*|others_*|stop_server*) ;; *) unplug ;; esac
}

stop_server() { kill $server; }
new_server() {
  kill $manager $source $other $device 2> /dev/null; exec 3>&-
  wait $server $manager $device 2> /dev/null
  rm -f "$work/plug" "$work/id"
  start_server
}

# While the stream is stopped, another program uses the same device. The session
# manager suspends a device after some seconds, and that is no loss.
others() {
  for i in 1 2; do
    timeout 6 pw-play --target lost.sink "$work/second.wav" 3>&- 4>&- || fail "another program does not play while the stream is stopped"
    if [ -n "$source" ]; then
      rm -f "$work/record.wav"
      timeout 2 pw-record --target lost.source "$work/record.wav" 3>&- 4>&-
      [ "$(wc -c < "$work/record.wav")" -gt 100000 ] || fail "another program does not record while the stream is stopped"
    fi
    [ $i = 1 ] && sleep 7
  done
  healthy
}
# and then the stream runs again
others_restart() {
  others
  echo runs >&4
  sleep 2
  healthy
  unplug
}
# or the device goes away while the stream is stopped. That is reported at once.
others_unplug() {
  others
  unplug
  told
}
told() {
  sleep 1
  grep -q "error callback, type 5" "$work/log" || fail "the loss was not reported while the stream was stopped"
}
stop_server_stopped() { stop_server; told; }
# the application stops and starts, or closes and opens, all the time meanwhile
unplug_between() { echo >&4; sleep 1; unplug; }

trap '' PIPE
start_server
run_case output running unplug
run_case output restart unplug
run_case output start unplug
run_case output open unplug
run_case output running remove_sink
run_case output restart remove_sink
run_case output start remove_sink
run_case output open remove_sink
run_case input running remove_source
run_case input open remove_source
run_case duplex running remove_sink
run_case duplex running remove_source
run_case duplex restart remove_source
run_case duplex open remove_source
run_case output running move
run_case output running unlink
run_case output restart unlink_stopped
run_case output running patch
run_case output running extra
# WirePlumber 0.4 connects nothing any more after that, also no other program,
# and has no such filters.
case $(wireplumber --version) in
  *libwireplumber\ 0.4.*) echo "SKIPPED: output, restart_manager and remove_filter" ;;
  *) run_case output running restart_manager
     run_case output restart restart_manager_stopped
     run_case output running remove_filter ;;
esac
run_case output start unplug_reuse
if [ -n "$stops" ]; then
  echo "== stops"
  plug
  "$stops" pipe 10 lost.sink -lost.source 3>&- || failures=$((failures + 1))
  unplug
fi
for direction in output input duplex; do
  run_case $direction restart others_restart
  run_case $direction ended others_restart
  run_case $direction restart others_unplug
  for i in 1 2 3; do run_case $direction stops unplug_between; run_case $direction closes unplug_between; done
done
for direction in output input duplex; do
  run_case $direction restart stop_server_stopped
  new_server
done
run_case output running stop_server

[ $failures -eq 0 ] && echo passed || echo "$failures failed"
[ $failures -eq 0 ]
