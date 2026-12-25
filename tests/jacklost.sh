#!/bin/sh
# Checks what RtAudio does when the JACK server is gone, without a sound
# card: a server of its own runs with the "dummy" driver, and is killed.
#
# usage: jacklost.sh <path of the devicelost program> [path of streamstops]

program=$1
stops=${2:-}
work=$(mktemp -d)
export JACK_DEFAULT_SERVER="rtaudio-test-$$" JACK_NO_START_SERVER=1
failures=0
server=

start_server() {
  jackd --no-realtime -d dummy -r 48000 -p 256 > "$work/jackd" 2>&1 & server=$!
  jack_wait -w -t 10 > /dev/null || { cat "$work/jackd"; exit 2; }
}
trap 'kill $server 2> /dev/null; rm -rf "$work"' EXIT

# run_case <mode> <signal for the server>
run_case() {
  echo "== $1, the server gets SIG$2"
  start_server
  mkfifo "$work/line"
  timeout 30 "$program" system output "$1" 8 < "$work/line" > "$work/log" 2>&1 & pid=$!
  exec 3> "$work/line"
  i=0
  while ! grep -q '^ready' "$work/log" && kill -0 $pid 2> /dev/null && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
  kill -"$2" $server
  wait $server 2> /dev/null
  sleep 0.5
  echo >&3
  exec 3>&-
  if ! wait $pid; then failures=$((failures + 1)); echo "FAILED"; fi
  sed 's/^/   /' "$work/log"
  rm -f "$work/line"
}

trap '' PIPE
for signal in TERM KILL; do
  for mode in running stopped restart start; do run_case $mode $signal; done
done

if [ -n "$stops" ]; then
  echo "== stops"
  start_server
  "$stops" jack 10 || failures=$((failures + 1))
fi

[ $failures -eq 0 ] && echo passed || echo "$failures failed"
[ $failures -eq 0 ]
