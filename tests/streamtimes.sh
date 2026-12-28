#!/bin/bash
# Runs streamtimes without a sound card, on a server of its own whose device
# plays nothing. The input hears the output, so both time stamps of the same
# sound are compared.
# On a busy computer JACK and PipeWire miss cycles, unless this script has the right
# to run threads in real time ("ulimit -r" is not 0). It uses that if it can.
# PipeWire needs pipewire, wireplumber, cc and pkg-config, and must run in
# "dbus-run-session --".
#
# usage: streamtimes.sh jack|pulse|pipe <path of the streamtimes program> [path of streamchain] [path of formats] [path of pipecycles] [path of piperealtime]

api=$1
program=$2
chain=${3:-}
formats=${4:-}
cycles=${5:-}
realtimes=${6:-}
here=$(cd "$(dirname "$0")" && pwd)
export XDG_RUNTIME_DIR=$(mktemp -d)
chmod 700 "$XDG_RUNTIME_DIR"
work=$XDG_RUNTIME_DIR
failures=0
realtime=$(ulimit -r 2> /dev/null) || realtime=0 # not every system has this limit
trap 'kill $(jobs -p) 2> /dev/null; rm -rf "$work"' EXIT

run() { timeout 200 "$program" "$api" "$@" || failures=$((failures + 1)); }
chain() { [ -z "$chain" ] || timeout 100 "$chain" "$api" "$@" || failures=$((failures + 1)); }
formats() { [ -z "$formats" ] || timeout 100 "$formats" "$api" "$@" || failures=$((failures + 1)); }

case $api in
jack)
  export JACK_DEFAULT_SERVER="rtaudio-test-$$" JACK_NO_START_SERVER=1
  how=--no-realtime
  [ "$realtime" = 0 ] || how="--realtime -P 20"
  jackd $how -d dummy -r 48000 -p 256 > "$work/log" 2>&1 &
  jack_wait -w -t 10 > /dev/null || { cat "$work/log"; exit 2; }
  run "" ""
  run "" RtApiJack 1 # the recorder is connected to the player itself
  chain 100 333 2048 512 256
  formats "" streamtimes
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
  cc -o "$work/device" "$here/pipedevice.c" $(pkg-config --cflags --libs libpipewire-0.3) || exit 2
  pipewire > "$work/log" 2>&1 &
  sleep 1
  wireplumber > /dev/null 2>&1 &
  sleep 3
  # Before 1.4, the threads of a program only run in real time with this one.
  # RtAudio asks for it itself, so only the other programs get it here.
  config=client.conf
  if [ "$realtime" != 0 ] && [ -e /usr/share/pipewire/client-rt.conf ]; then config=client-rt.conf; fi
  mkfifo "$work/plug"
  PIPEWIRE_CONFIG_NAME=$config "$work/device" < "$work/plug" > "$work/id" &
  exec 3> "$work/plug"
  for i in $(seq 50); do [ -s "$work/id" ] && break; sleep 0.1; done
  of_device="object.linger=true audio.position=[FL FR] device.id=$(cat "$work/id")"
  pw-cli create-node adapter "{ factory.name=support.null-audio-sink node.name=test.sink media.class=Audio/Sink $of_device }" > /dev/null
  # The source gives what the node test.loop gets: silence, and more from below.
  pw-cli create-node adapter "{ factory.name=support.null-audio-sink node.name=test.quiet media.class=Audio/Sink object.linger=true audio.position=[FL FR] }" > /dev/null
  PIPEWIRE_CONFIG_NAME=$config pw-loopback --capture-props="{ node.name=test.loop stream.capture.sink=true target.object=test.quiet }" \
    --playback-props="{ node.name=test.source media.class=Audio/Source $of_device }" > /dev/null 2>&1 3>&- &
  sleep 2
  run test.sink test.source
  # The source gives it in the same cycle. The monitor of the sink would be one
  # cycle later, and does not say so.
  # pw-link can wait for good if the stream closes at that moment.
  # Version 1.0 can lose the buffers of an output that gets a second connection
  # while it makes the first one, and the stream is silent. So the one to the
  # sink must have been there for a while.
  links=""
  while sleep 0.05; do
    before=$links
    links=$(timeout 0.5 pw-link -l)
    for c in FL FR; do
      for name in streamtimes formats chain-player pipecycles; do
        case $before in *"|<- $name:output_$c"*) timeout 0.5 pw-link $name:output_$c test.loop:input_$c ;; esac
      done
    done 2> /dev/null
  done 3>&- &
  # Before 1.4, PipeWire does not say exactly what its converter of the sample
  # rate holds back: 15 frames are missing with 32000 Hz.
  converted=0.1
  pkg-config --atleast-version=1.4 libpipewire-0.3 || converted=0.6
  run test.sink test.source 0.1 0.1 $converted
  formats test.sink test.source
  chain 128 1024 512 256 # shared computers often miss shorter cycles
  chain -128 256
  # Its server has 48000 Hz, and makes 512 of these 480 frames.
  if [ -n "$cycles" ]; then
    timeout 100 "$cycles" 44100 480 || failures=$((failures + 1))
    timeout 100 "$cycles" 48000 480 || failures=$((failures + 1))
  fi
  if [ -n "$realtimes" ]; then
    timeout 60 "$realtimes" || failures=$((failures + 1))
    # Without the right, the stream runs as well.
    (ulimit -r 0; timeout 60 "$realtimes") || failures=$((failures + 1))
  fi
  # The program calls the two directions of a stream on two threads then, in any
  # order. Versions that cannot do this ignore it.
  for d in client client-rt; do
    mkdir -p "$work/pipewire/$d.conf.d"
    echo "context.properties = { context.num-data-loops = 2 }" > "$work/pipewire/$d.conf.d/loops.conf"
  done
  chain 128 1024 512 256
  ;;
esac

[ $failures -eq 0 ] && echo passed || { echo "$failures failed"; tail -20 "$work/log"; }
[ $failures -eq 0 ]
