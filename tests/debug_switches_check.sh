#!/bin/sh
# Every name given to debug::Value or debug::On in the sources is in the table that --debug-list prints.
# Usage: debug_switches_check.sh <the program> <the source folder>
set -eu
known=$("$1" --debug-list | awk '{print $1}')
bad=0
for name in $(grep -rhoE 'debug::(Value|On)\("[^"]+"\)' "$2/src" "$2/tests" | sed -E 's/.*\("([^"]+)"\)/\1/' | sort -u); do
    printf '%s\n' "$known" | grep -qxF -- "$name" || { echo "not in the table: $name"; bad=1; }
done
exit $bad
