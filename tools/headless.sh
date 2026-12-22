#!/usr/bin/env bash
# One scripted session without a window: start | cmd COMMAND... | shot NAME | stop. See README.md.
# VIRTUAL_WII_U_RUN: where the session's files go. VIRTUAL_WII_U_DATA: the data folder, when not the default one.
# VIRTUAL_WII_U_APP: the program, when not build/virtual-wii-u.
set -eu
umask 077
HERE=$(cd "$(dirname "$0")/.." && pwd)
APP=${VIRTUAL_WII_U_APP:-$HERE/build/virtual-wii-u}
RUN=${VIRTUAL_WII_U_RUN:-$HERE/build/headless}
mkdir -p "$RUN" && RUN=$(cd "$RUN" && pwd)
fail() { echo "$*" >&2; exit 1; }
running() { [[ -s "$RUN/pid" ]] && kill -0 "$(cat "$RUN/pid")" 2>/dev/null; }
send() { running && [[ -p "$RUN/ctl" ]] || fail "No session in $RUN"; printf '%s\n' "$*" > "$RUN/ctl"; }
case ${1:-} in
    start)
        shift
        [[ -x "$APP" ]] || fail "Build the program first ($APP)."
        running && fail "A session is already running in $RUN"
        cd "$RUN"
        rm -f ctl
        data=()
        [[ -n ${VIRTUAL_WII_U_DATA:-} ]] && data=(--data "$VIRTUAL_WII_U_DATA")
        env "$@" nohup "$APP" --headless --control "$RUN/ctl" "${data[@]}" </dev/null >run.log 2>&1 &
        echo $! >pid
        for _ in $(seq 300); do [[ -p ctl ]] && exit 0; running || break; sleep 0.1; done
        fail "The session did not start. See $RUN/run.log."
        ;;
    cmd) shift; send "$@" ;;
    shot)
        [[ -n ${2:-} && ! $2 =~ [^a-zA-Z0-9_-] ]] || fail "Use letters, digits, _ or - for the name."
        send "shot $RUN/$2"
        for _ in $(seq 100); do [[ -s "$RUN/${2}_tv.png" ]] && exit 0; sleep 0.1; done
        fail "No screenshot appeared."
        ;;
    stop)
        send quit
        while running; do sleep 0.5; done     # it saves what the console wrote before it exits
        ;;
    *) fail "Usage: $0 start [VAR=value ...] | cmd COMMAND | shot NAME | stop" ;;
esac
