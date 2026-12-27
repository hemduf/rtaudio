#!/bin/bash
# Runs duplexclocks without a sound card: the input and the output of a duplex
# stream have clocks that differ, as those of two devices always do.
#
# With ALSA, the devices are two cables of the kernel module snd-aloop, which
# this loads, so it must run as root, and needs aplay, arecord and amixer.
# With PulseAudio it has a server of its own, whose source gets its sound faster
# or slower.
# With CoreAudio, the devices are BlackHole 2ch and BlackHole 16ch, virtual ones
# that must be installed, and corepipe must be beside the program.
#
# OUTPUT and INPUT are the names of other ALSA devices for the stream, which must
# lead to the same cables, as "default" with dmix and dsnoop.
#
# usage: duplexclocks.sh alsa|pulse|core <path of the duplexclocks program> [<ppm> [seconds] [frames] [stall ms]]

api=$1
program=$2
shift 2
work=$(mktemp -d)
failures=0
trap 'kill $(jobs -p) 2> /dev/null; rm -rf "$work"' EXIT
raw="-f S32_LE -r 48000 -c 2"

case $api in
alsa)
  modprobe snd-aloop enable=1,1 index=0,1 id=A,B || exit 2
  # run <ppm> [seconds] [frames] [stall ms]
  run() {
    amixer -q -c B cset iface=PCM,name='PCM Rate Shift 100000',device=1 $(awk "BEGIN { printf \"%.0f\", 100000 / ( 1 + $1 / 1000000 ) }") || exit 2
    "$program" alsa ${OUTPUT:-hw:A,0} ${INPUT:-hw:B,1} $1 "exec aplay -q -D hw:B,0 -t raw $raw -B 500000 -F 10000" \
      "exec arecord -q -D hw:A,1 -t raw $raw -B 500000 -F 10000" "${@:2}" || failures=$((failures + 1))
  }
  ;;
pulse)
  export XDG_RUNTIME_DIR=$work PULSE_RUNTIME_PATH=$work/pulse HOME=$work
  unset PULSE_SERVER
  run() {
    # With shared memory, PulseAudio 17 sometimes aborts when a client leaves
    # (its issue 824). Without a server, the writer would wait for the pipe forever.
    pulseaudio -n --daemonize=no --exit-idle-time=-1 --disable-shm=yes --load=module-native-protocol-unix \
      --load="module-null-sink sink_name=x rate=48000 format=s32le" \
      --load="module-pipe-source source_name=y file=$work/pipe rate=48000 format=s32le channels=2" > "$work/log" 2>&1 &
    for i in $(seq 50); do pactl info > /dev/null 2>&1 && break; sleep 0.1; done
    pactl info > /dev/null || { echo "no server:"; cat "$work/log"; exit 2; }
    "$program" pulse x y $1 "exec cat > $work/pipe" \
      "exec parec -d x.monitor --raw --format=s32le --rate=48000 --channels=2 --latency-msec=20" "${@:2}" || failures=$((failures + 1))
    kill -0 $! 2> /dev/null || { echo "the server has ended:"; cat "$work/log"; failures=$((failures + 1)); }
    kill $! 2> /dev/null
    wait $! 2> /dev/null
    rm -f "$work/pipe"
  }
  ;;
core)
  pipe=$(dirname "$program")/corepipe
  trap '"$pipe" clock BlackHole16ch_UID 0; rm -rf "$work"' EXIT
  run() {
    "$pipe" clock BlackHole16ch_UID $1 || exit 2
    export COREPIPE_GAPS=$work/gaps
    rm -f "$COREPIPE_GAPS"
    "$program" core BlackHole2ch_UID BlackHole16ch_UID $1 "exec '$pipe' play BlackHole16ch_UID" "exec '$pipe' record BlackHole2ch_UID" "${@:2}" || failures=$((failures + 1))
  }
  ;;
*)
  echo "usage: duplexclocks.sh alsa|pulse|core <path of duplexclocks> [<ppm> [seconds] [frames] [stall ms]]"
  exit 2
  ;;
esac

if [ $# -gt 0 ]; then
  run "$@"
else
  run 0 20
  run 1000 40
  run -1000 40
  run 0 20 256 40
  run 0 20 256 300
fi

[ $failures -eq 0 ] && echo passed || echo "$failures failed"
[ $failures -eq 0 ]
