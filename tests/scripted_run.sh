#!/bin/zsh
# The whole machine, end to end, without a window: the console starts from the dumps, the GamePad joins and shows
# the console's picture, System Settings is opened from the Wii U Menu (a title switch, and one-channel GamePad
# sound) and left again, the console is shut down and started again from the GamePad's Quick Start Menu. Needs the
# dumps, with a GamePad paired in this emulator; takes about five minutes. Prints what failed and exits 1, or "passed".
set -u
HERE=${0:A:h}/..
RUN=${VIRTUAL_WII_U_RUN:-$HERE/build/scripted}
export VIRTUAL_WII_U_RUN=$RUN
H="$HERE/tools/headless.sh"
LOG="$RUN/run.log"
failed=0
check() { if eval "$2"; then print -- "ok    $1"; else print -- "FAIL  $1"; failed=1; fi }
until_log() {   # until_log PATTERN SECONDS
    for i in {1..$(( $2 * 2 ))}; do grep -aq -- "$1" "$LOG" && return 0; kill -0 "$(<"$RUN/pid")" 2>/dev/null || return 1; sleep 0.5; done
    return 1
}
# Retail firmware omits the debug VPAD prints. Watch the title metadata reads after each input.
titles() { grep -aic "Loading meta.xml for 000500101004${1}[012]00" "$LOG" }
sound_ok() {    # the last 3 reports of the GamePad's sound output: playing, never empty, no jumps
    local last; last=$(grep -a "^\[aout\] rate" "$LOG" | tail -3)
    [[ $(print -- "$last" | grep -c "queue empty 0 frames, jumps 0") == 3 ]] && ! print -- "$last" | grep -q "rms 0,"
}
# Never remove an arbitrary user-provided directory or a running session.
if [[ -e "$RUN" ]]; then
    if [[ -s "$RUN/pid" ]] && kill -0 "$(<"$RUN/pid")" 2>/dev/null; then
        print -u2 "A session is running in $RUN"; exit 1
    fi
    RUN=$(mktemp -d "$RUN/session.XXXXXX") || exit 1
    export VIRTUAL_WII_U_RUN=$RUN
    LOG="$RUN/run.log"
fi
mkdir -p "$RUN" || exit 1
"$H" start "VIRTUAL_WII_U_DEBUG=pad.audio.state pad.print" || exit 1
check "the console reaches the Wii U Menu"            'until_log "PERF [3-9][0-9]" 120'
check "the GamePad joined the console's network"      'grep -aq "station .* joined" "$LOG"'
"$H" shot menu
check "the GamePad shows a picture"                   '[[ $(stat -f %z "$RUN/menu_pad.png") -gt 20000 ]]'
check "GamePad sound in the Menu"                     'sound_ok'
check "the disc drive and the console share a key"    'grep -aq "ODD\] the console proved it holds the drive.s key" "$LOG"'
# The Wii Remote (paired in this emulator before: "remote sync", then "sync"): a button makes it call the console.
"$H" cmd remote press a 200
check "the Wii Remote reconnects with its stored key" 'until_log "REMOTE\] channel 0x13 is open" 15'
check "the console sets it up and reads it"           'until_log "REMOTE\] the console asks for reports of kind 0x3" 20'
n=$(titles 7)
"$H" cmd touch 400 105 150; sleep 2; "$H" cmd touch 400 105 150
check "System Settings starts"                        'for i in {1..80}; do [[ $(titles 7) -gt $n ]] && break; sleep 0.5; done; [[ $(titles 7) -gt $n ]]'
sleep 20
"$H" shot settings
check "the GamePad's picture changed"                 '! cmp -s "$RUN/menu_pad.png" "$RUN/settings_pad.png"'
check "GamePad sound in System Settings"              'sound_ok'
n=$(titles 0)
"$H" cmd press b 200; sleep 3; "$H" cmd press a 200
check "back to the Wii U Menu"                        'for i in {1..180}; do [[ $(titles 0) -gt $n ]] && break; sleep 0.5; done; [[ $(titles 0) -gt $n ]]'
# (This step has failed once in many runs with the machine no longer advancing: keep where it was.)
(( failed )) && [[ ! -e "$RUN/stall_sample.txt" ]] && sample "$(<"$RUN/pid")" 2 -file "$RUN/stall_sample.txt" >/dev/null 2>&1
# The Menu shows "Please wait..." while it loads, for a time that varies: look until its own screen is up.
for i in {1..10}; do sleep 6; "$H" shot back; [[ $(stat -f %z "$RUN/back_pad.png") -gt 100000 ]] && break; done
check "the GamePad shows the Menu again"              '[[ $(stat -f %z "$RUN/back_pad.png") -gt 100000 ]]'
# Start a new sample window after the menu appears. The transition itself is silent.
reports=$(grep -ac '^\[aout\] rate' "$LOG")
for i in {1..24}; do
    (( $(grep -ac '^\[aout\] rate' "$LOG") >= reports + 3 )) && break
    sleep 0.5
done
check "three new audio reports after the menu appears" '(( $(grep -ac "^\[aout\] rate" "$LOG") >= reports + 3 ))'
check "GamePad sound after coming back"               'sound_ok'
if [[ ${1:-} == --menu ]]; then
    "$H" stop
    exit $failed
fi
# Power: the GamePad's POWER button held shuts the console down; both go to stand-by; POWER on the GamePad then
# shows its Quick Start Menu, and "Wii U Menu" there wakes the console over the air. (The first time ever, the
# GamePad shows an introduction before the menu: step through it by hand once. The console's stand-by timer
# wakes it for 20 s to update the GamePad's menu 15 s after it went off; the steps here come before that.)
standbys() { grep -ac "POWER\] the console is in stand-by" "$LOG" }
"$H" cmd press power 1500
check "the GamePad goes to stand-by"                  'until_log "the GamePad is in stand-by" 40'
check "the console switches itself off"               'until_log "POWER\] the console is in stand-by" 40'
"$H" cmd press power 200
check "the GamePad shows its Quick Start Menu"        'until_log "SUBACTIVE\] menu screen state" 12'
"$H" shot quick
"$H" cmd touch 570 447 150; sleep 2; "$H" cmd touch 640 447 150
check "the GamePad's wake packet starts the console"  'until_log "wake packet switches the console on" 20'
n=$(grep -ac "ACTIVE\] streaming state" "$LOG")
check "the GamePad shows the console's picture again" 'for i in {1..120}; do [[ $(grep -ac "ACTIVE\] streaming state" "$LOG") -gt $n ]] && break; sleep 0.5; done; [[ $(grep -ac "ACTIVE\] streaming state" "$LOG") -gt $n ]]'
# The console's own POWER button: off while it runs, then on again, which also wakes the GamePad.
sleep 20
s=$(standbys)
g=$(grep -ac "uic\] the GamePad is in stand-by" "$LOG")
"$H" cmd power
check "the console's POWER button switches it off"    'for i in {1..80}; do [[ $(standbys) -gt $s ]] && break; sleep 0.5; done; [[ $(standbys) -gt $s ]]'
# The GamePad needs a moment longer than the console to reach stand-by; a console switched on before that finds it
# still awake, and its wake packet finds nobody asleep.
check "the GamePad goes to stand-by too"              'for i in {1..60}; do [[ $(grep -ac "uic\] the GamePad is in stand-by" "$LOG") -gt $g ]] && break; sleep 0.5; done; [[ $(grep -ac "uic\] the GamePad is in stand-by" "$LOG") -gt $g ]]'
sleep 1
n=$(grep -ac "ACTIVE\] streaming state" "$LOG")
"$H" cmd power
check "and on again"                                  'until_log "POWER button switches the console on" 10'
check "the console wakes the GamePad"                 'until_log "woken by the console.s wake packet" 30'
check "the GamePad shows the console's picture"       'for i in {1..120}; do [[ $(grep -ac "ACTIVE\] streaming state" "$LOG") -gt $n ]] && break; sleep 0.5; done; [[ $(grep -ac "ACTIVE\] streaming state" "$LOG") -gt $n ]]'
check "the host chip's firmware never failed"         '! grep -aq "resetting DRH" "$LOG"'
check "no timestamp complaints from the GamePad"      '[[ $(grep -ac "timesync mismatch" "$LOG") -lt 5 ]]'
check "the GamePad's processor never stopped"         '! grep -aq "^\[gamepad\] stopped" "$LOG"'
"$H" stop
(( failed )) && { print -- "failed: see $LOG"; exit 1; }
print -- "passed"
