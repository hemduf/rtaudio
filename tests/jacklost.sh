#!/bin/sh
# Checks what RtAudio does when the JACK server is gone, without a sound
# card: a server of its own runs with the "dummy" driver, and is killed.
#
# usage: jacklost.sh <path of the devicelost program> [path of streamstops] [--realtime]
#
# "--realtime" needs the right to it (ulimit -r). JACK then also cancels its
# threads, which it does not do otherwise.

program=$1
stops=${2:-}
realtime=${3:---no-realtime}
work=$(mktemp -d)
export JACK_DEFAULT_SERVER="rtaudio-test-$$" JACK_NO_START_SERVER=1
failures=0
server=

"${CC:-cc}" -shared -fPIC -o "$work/jackkill.so" "$(dirname "$0")/jackkill.c" -ldl || exit 2

start_server() {
  jackd $realtime -d dummy -r 48000 -p 256 > "$work/jackd" 2>&1 & server=$!
  jack_wait -w -t 10 > /dev/null || { cat "$work/jackd"; exit 2; }
}
# "jackd" sometimes runs on but refuses each program after the first client
# has left (2 of 1440 times). The program under
# test then finds no device (77), or waits for the server until its time is
# over (124) and has no stream. The case was not tested then, and is done again
# with another server, at most three times.
is_deaf() {
  { [ $1 -eq 77 ] || { [ $1 -eq 124 ] && ! grep -q '^ready' "$work/log"; }; } && echo "   this server gave no device, another one is started"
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
  wait $pid; result=$?
  sed 's/^/   /' "$work/log"
  rm -f "$work/line"
  # The server has gone here, so the program must not wait for it (124).
  if [ ${3:-0} -lt 3 ] && [ $result -eq 77 ] && is_deaf $result; then run_case "$1" "$2" $((${3:-0} + 1)); return; fi
  [ $result -eq 0 ] || { failures=$((failures + 1)); echo "FAILED"; }
}

trap '' PIPE
for signal in TERM KILL; do
  for mode in running stopped restart start open; do run_case $mode $signal; done
done

# The server ends while stopStream() waits for it.
for late in "" 1; do
  echo "== the server ends inside of jack_deactivate()${late:+, after its work}"
  for try in 1 2 3; do
    start_server
    echo | JACK_KILL_PID=$server ${late:+env JACK_KILL_LATE=1} env LD_PRELOAD="$work/jackkill.so" \
      timeout 30 "$program" system output stop 8 > "$work/log" 2>&1
    result=$?
    kill $server 2> /dev/null # runs on if the program had no stream
    wait $server 2> /dev/null
    is_deaf $result || break
  done
  [ $result -eq 0 ] || { failures=$((failures + 1)); echo "FAILED"; }
  sed 's/^/   /' "$work/log"
done

if [ -n "$stops" ]; then
  echo "== stops"
  start_server
  # The recorder is connected to the player itself, so it hears each sample.
  "$stops" jack 10 "" RtApiJack || failures=$((failures + 1))
fi

[ $failures -eq 0 ] && echo passed || echo "$failures failed"
[ $failures -eq 0 ]
