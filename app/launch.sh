#!/bin/sh
cd "$(dirname "$0")" || exit 1
# The log stays in memory until the end. Even a few KB written while playing can stop the card for a second or more, and
# everything that has to be read then waits.
log=/tmp/celeste.log
[ -s $log ] && cp $log log.last.txt # a run that was cut off
keep() { [ -s $log ] && cp $log log.txt && : > $log; }
trap keep EXIT
trap 'exit 143' INT TERM HUP
sh runtime/start.sh > $log 2>&1
keep
sync
