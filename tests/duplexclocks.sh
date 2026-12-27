#!/bin/bash
# Runs duplexclocks without a sound card: the input and the output of a duplex
# stream have clocks that differ, as those of two devices always do.
#
# The devices are two cables of the kernel module snd-aloop, which
# this loads, so it must run as root, and needs aplay, arecord and amixer.
#
# OUTPUT and INPUT are the names of other ALSA devices for the stream, which must
# lead to the same cables, as "default" with dmix and dsnoop.
#
# usage: duplexclocks.sh alsa <path of the duplexclocks program> [<ppm> [seconds] [frames] [stall ms]]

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
*)
  echo "usage: duplexclocks.sh alsa <path of duplexclocks> [<ppm> [seconds] [frames] [stall ms]]"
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
