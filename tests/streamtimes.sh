#!/bin/bash
# Runs streamtimes without a sound card, on a server of its own whose device
# plays nothing. The input hears the output, so both time stamps of the same
# sound are compared.
# PipeWire needs pipewire, wireplumber, cc and pkg-config, and must run in
# "dbus-run-session --".
#
# usage: streamtimes.sh jack|pulse|pipe <path of the streamtimes program> [path of formats] [path of streamchain]

api=$1
program=$2
formats=${3:-}
chain=${4:-}
here=$(cd "$(dirname "$0")" && pwd)
export XDG_RUNTIME_DIR=$(mktemp -d)
chmod 700 "$XDG_RUNTIME_DIR"
work=$XDG_RUNTIME_DIR
failures=0
trap 'kill $(jobs -p) 2> /dev/null; rm -rf "$work"' EXIT

run() { timeout 200 "$program" "$api" "$@" || failures=$((failures + 1)); }
formats() { [ -z "$formats" ] || timeout 100 "$formats" "$api" "$@" || failures=$((failures + 1)); }
chain() { [ -z "$chain" ] || timeout 100 "$chain" "$api" "$@" || failures=$((failures + 1)); }

case $api in
jack)
  export JACK_DEFAULT_SERVER="rtaudio-test-$$" JACK_NO_START_SERVER=1
  jackd --no-realtime -d dummy -r 48000 -p 256 > "$work/log" 2>&1 &
  jack_wait -w -t 10 > /dev/null || { cat "$work/log"; exit 2; }
  run "" ""
  run "" RtApiJack 1 # the recorder is connected to the player itself
  formats "" streamtimes
  chain 100 333 2048 512 256
  ;;
pulse)
  pulseaudio -n --daemonize=no --exit-idle-time=-1 --load=module-native-protocol-unix \
    --load="module-null-sink sink_name=x rate=48000" \
    --load="module-pipe-sink sink_name=other file=$work/pipe rate=48000 use_system_clock_for_timing=yes" > "$work/log" 2>&1 &
  for i in $(seq 50); do pactl info > /dev/null 2>&1 && break; sleep 0.1; done
  cat "$work/pipe" > /dev/null &
  run x x.monitor
  run other - # a device that cannot take sound back tells less
  run x x.monitor 3
  formats x x.monitor
  ;;
pipe)
  export XDG_CONFIG_HOME=$work
  mkdir -p "$work/pipewire/pipewire.conf.d"
  echo 'context.spa-libs = { audiotestsrc = audiotestsrc/libspa-audiotestsrc }' > "$work/pipewire/pipewire.conf.d/test.conf"
  cc -o "$work/device" "$here/pipedevice.c" $(pkg-config --cflags --libs libpipewire-0.3) || exit 2
  pipewire > "$work/log" 2>&1 &
  sleep 1
  wireplumber > /dev/null 2>&1 &
  sleep 3
  mkfifo "$work/plug"
  "$work/device" < "$work/plug" > "$work/id" &
  exec 3> "$work/plug"
  for i in $(seq 50); do [ -s "$work/id" ] && break; sleep 0.1; done
  of_device="object.linger=true audio.position=[FL FR] device.id=$(cat "$work/id")"
  pw-cli create-node adapter "{ factory.name=support.null-audio-sink node.name=test.sink media.class=Audio/Sink $of_device }" > /dev/null
  pw-cli create-node adapter "{ factory.name=audiotestsrc node.name=test.source media.class=Audio/Source $of_device }" > /dev/null
  sleep 1
  run fake.device fake.device
  # The input stream gets the output stream itself, whatever the server has
  # connected. The monitor of the sink would be one cycle later, and does not
  # say so.
  while sleep 0.05; do
    for pair in streamtimes:streamtimes chain-player:chain-through chain-through:chain-recorder; do
      for c in FL FR; do
        from_port=${pair%:*}:output_$c
        to=${pair#*:}:input_$c
        pw-link -i 2> /dev/null | grep -q "^$to$" || continue
        others=$(pw-link -i -l 2> /dev/null | awk -v to=$to '/^[^ ]/ { this = $1 } /\|<-/ && this == to { print $NF }')
        for from in $others; do [ $from = $from_port ] || pw-link -d $from $to 2> /dev/null; done
        pw-link $from_port $to 2> /dev/null
      done
    done
  done 3>&- &
  run fake.device fake.device 0.1
  formats fake.device fake.device
  chain
  ;;
esac

[ $failures -eq 0 ] && echo passed || { echo "$failures failed"; tail -20 "$work/log"; }
[ $failures -eq 0 ]
