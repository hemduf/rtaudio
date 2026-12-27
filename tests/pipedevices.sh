#!/bin/bash
# Checks the list of the PipeWire devices without a sound card: a server of its
# own has sinks and sources with known names and channels, some of them on one
# device from pipedevice.c. Then the server ends while a list is made.
# Needs pipewire, wireplumber, cc and pkg-config, and must run in
# "dbus-run-session --".
#
# usage: pipedevices.sh <path of the pipedevices program>

program=$1
here=$(cd "$(dirname "$0")" && pwd)
export XDG_RUNTIME_DIR=$(mktemp -d)
chmod 700 "$XDG_RUNTIME_DIR"
work=$XDG_RUNTIME_DIR
failures=0
trap '' PIPE # a program that has ended does not read its line
trap 'kill -CONT $(jobs -p) 2> /dev/null; kill $(jobs -p) 2> /dev/null; rm -rf "$work"' EXIT

fail() { failures=$((failures + 1)); echo "FAILED: $1"; }

cc -o "$work/device" "$here/pipedevice.c" $(pkg-config --cflags --libs libpipewire-0.3) || exit 2

start_server() {
  pipewire > "$work/pipewire.log" 2>&1 & server=$!
  for i in $(seq 50); do timeout 1 pw-cli info 0 > /dev/null 2>&1 && return; sleep 0.1; done
  cat "$work/pipewire.log"
  exit 2
}

# create <name> <class> <channels> [more properties]
create() {
  pw-cli create-node adapter "{ factory.name=support.null-audio-sink node.name=$1 media.class=$2 object.linger=true audio.position=[$3] ${4:-} }" > /dev/null
}

start_server
wireplumber > "$work/wireplumber.log" 2>&1 &
sleep 2
mkfifo "$work/plug" "$work/line"
"$work/device" < "$work/plug" > "$work/id" &
exec 3> "$work/plug"
for i in $(seq 50); do [ -s "$work/id" ] && break; sleep 0.1; done
card="device.id=$(cat "$work/id")"

# the loudspeakers and the HDMI output of one card.
create card.speakers Audio/Sink "FL FR" "node.description=\"Card Speakers\" $card"
create card.hdmi Audio/Sink "FL FR FC LFE RL RR SL SR" "node.description=\"Card HDMI\" $card"
# without a card, and without a description.
create virtual.sink Audio/Sink "FL FR FC LFE RL RR"
create virtual.source Audio/Source/Virtual "FL FR" "node.description=\"Virtual Source\""
create other.source Audio/Source/Virtual "FL FR FC" "node.description=\"Other Source\""
create both Audio/Duplex "FL FR" "node.description=Both"
# a stream can only ask for a name and a direction.
create same.name Audio/Sink "FL FR FC LFE" "node.description=\"Same Name\""
create same.name Audio/Source/Virtual "FL FR" "node.description=\"Same Name\""
# its number of channels is not the one of its formats, and one that makes no sense.
pw-cli create-node adapter "{ factory.name=support.null-audio-sink node.name=told media.class=Audio/Sink object.linger=true audio.channels=4 audio.position=[FL FR FC LFE RL RR] }" > /dev/null
pw-cli create-node adapter "{ factory.name=support.null-audio-sink node.name=nonsense media.class=Audio/Sink object.linger=true audio.channels=-1 audio.position=[FL FR] }" > /dev/null

# set_default <sink|source> <name>: asks the session manager until it has done it
set_default() {
  for i in $(seq 50); do
    [ $((i % 10)) -ne 1 ] || timeout 2 pw-metadata 0 default.configured.audio.$1 "{ \"name\": \"$2\" }" Spa:String:JSON > /dev/null
    timeout 2 pw-metadata 0 default.audio.$1 | grep -q "\"$2\"" && return
    sleep 0.1
  done
  pw-metadata 0
  fail "$2 is not the default"
}

start_list() {
  timeout 40 "$program" list < "$work/line" > "$work/log" 2>&1 3>&- & pid=$!
  exec 4> "$work/line"
  lists=0
}
end_list() {
  exec 4>&-
  wait $pid || { fail "the list"; grep FAILED "$work/log"; }
}

# compare <what it is>: the list that the program prints now, and the one from stdin
compare() {
  sort > "$work/expected"
  [ $lists -eq 0 ] || echo >&4
  lists=$((lists + 1))
  for i in $(seq 50); do [ $(grep -c '^end' "$work/log") -ge $lists ] && break; sleep 0.1; done
  awk -v n=$lists '/^end/ { k++; next } k == n - 1' "$work/log" | sort > "$work/got"
  echo "== $1"
  diff "$work/expected" "$work/got" > "$work/diff" && sed 's/^/   /' "$work/got" || { cat "$work/diff"; fail "$1"; }
}

set_default sink card.hdmi
set_default source other.source
start_list
compare "all devices" <<'END'
card.speakers|Card Speakers|2 out|0 in|0 duplex|
card.hdmi|Card HDMI|8 out|0 in|0 duplex|default output
other.source|Other Source|0 out|3 in|0 duplex|default input
virtual.sink|virtual.sink|6 out|0 in|0 duplex|
virtual.source|Virtual Source|0 out|2 in|0 duplex|
both|Both|2 out|2 in|2 duplex|
same.name|Same Name|4 out|2 in|2 duplex|
told|told|4 out|0 in|0 duplex|
nonsense|nonsense|2 out|0 in|0 duplex|
END

# the program must see what has changed. The server gives the number of the
# removed device to a new one.
pw-cli destroy virtual.sink > /dev/null
sleep 0.3
create later.sink Audio/Sink "FL FR"
set_default sink card.speakers
set_default source virtual.source
compare "one has gone, one is new, and others are the default" <<'END'
card.speakers|Card Speakers|2 out|0 in|0 duplex|default output
card.hdmi|Card HDMI|8 out|0 in|0 duplex|
other.source|Other Source|0 out|3 in|0 duplex|
virtual.source|Virtual Source|0 out|2 in|0 duplex|default input
both|Both|2 out|2 in|2 duplex|
same.name|Same Name|4 out|2 in|2 duplex|
told|told|4 out|0 in|0 duplex|
nonsense|nonsense|2 out|0 in|0 duplex|
later.sink|later.sink|2 out|0 in|0 duplex|
END
end_list

for stream in "card.speakers output" "card.hdmi output" "later.sink output" "both output" "same.name output" \
              "virtual.source input" "other.source input" "both input" "same.name input"; do
  name=${stream% *}
  echo "== a stream: $stream"
  timeout 20 "$program" open $stream < "$work/line" > "$work/log" 2>&1 3>&- & pid=$!
  exec 4> "$work/line"
  for i in $(seq 50); do grep -q '^ready' "$work/log" && break; sleep 0.1; done
  # all its connections go to the device, and an input is not what the output plays.
  for i in $(seq 30); do
    timeout 2 pw-link -l > "$work/links"
    connected=$(awk '/^[^ ]/ { own = /^pipedevices:(output|input)_/ } own && /\|(->|<-)/ { sub( /:(playback|capture)_.*/, "", $2 ); print $2 }' "$work/links" | sort -u | tr '\n' ' ')
    [ "$connected" = "$name " ] && break
    sleep 0.1
  done
  echo "   connected to $connected"
  [ "$connected" = "$name " ] || { fail "not connected to this device"; cat "$work/links"; }
  echo >&4
  exec 4>&-
  wait $pid || { fail "the stream"; cat "$work/log"; }
done

# The session manager does not make any connection when it cannot use a node,
# so these come last: a microphone, what is behind another node, and no sound.
create card.microphone Audio/Source "FL" "node.description=\"Card Microphone\" $card"
create card.internal Audio/Source/Internal "FL FR" "$card"
create picture Video/Source "FL FR"
start_list
compare "a microphone" <<'END'
card.speakers|Card Speakers|2 out|0 in|0 duplex|default output
card.hdmi|Card HDMI|8 out|0 in|0 duplex|
card.microphone|Card Microphone|0 out|1 in|0 duplex|
other.source|Other Source|0 out|3 in|0 duplex|
virtual.source|Virtual Source|0 out|2 in|0 duplex|default input
both|Both|2 out|2 in|2 duplex|
same.name|Same Name|4 out|2 in|2 duplex|
told|told|4 out|0 in|0 duplex|
nonsense|nonsense|2 out|0 in|0 duplex|
later.sink|later.sink|2 out|0 in|0 duplex|
END
end_list
exec 3>&-

# the server does not answer, and ends then. Without a limit of time, a program
# that waits for the rest of the list would wait for good.
echo "== the server ends before the list comes"
kill -STOP $server
timeout -k 1 8 "$program" list < /dev/null > "$work/log" 2>&1 & pid=$!
sleep 1
kill -KILL $server
wait $pid; result=$?
sed 's/^/   /' "$work/log"
[ $result -eq 1 ] || fail "the program ended with $result"
[ $(grep -c '^error' "$work/log") -eq 1 ] || fail "this was not told"
[ "$(grep -v '^error' "$work/log")" = end ] || fail "there is a part of a list"
kill $(jobs -p) 2> /dev/null
wait 2> /dev/null

for i in $(seq 8); do
  echo "== the server ends at any moment, $i"
  start_server
  for n in $(seq 6); do create sink.$n Audio/Sink "FL FR"; done
  timeout -k 1 8 "$program" repeat > "$work/log" 2>&1 & pid=$!
  for k in $(seq 50); do grep -q '^ready' "$work/log" && break; sleep 0.1; done
  sleep 0.2$((RANDOM % 1000))
  kill -KILL $server
  wait $server 2> /dev/null
  wait $pid; result=$?
  sed 's/^/   /' "$work/log"
  [ $result -eq 0 ] || fail "the program ended with $result"
done

[ $failures -eq 0 ] && echo passed || echo "$failures failed"
[ $failures -eq 0 ]
