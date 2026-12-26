#!/bin/sh
# Started by launch.sh from the game's folder; output goes to log.txt
app=$PWD
echo "kernel $(uname -r); $(grep MemAvailable /proc/meminfo)"
unset LD_PRELOAD LD_LIBRARY_PATH
old=/mnt/SDCARD/App/Celeste # where versions before the move to Ports kept everything
if [ ! -d "$app/home" ] && [ -d "$old/home" ] && [ "$app" != "$old" ]; then
    cp -r "$old/home" "$app/home.new" && mv "$app/home.new" "$app/home" && echo "save files copied from $old"
fi
mkdir -p "$app/home"
export HOME="$app/home" XDG_DATA_HOME="$app/home" XDG_CONFIG_HOME="$app/home" TMPDIR=/tmp
export MONO_PATH="$app/runtime/lib" MONO_CFG_DIR="$app/runtime/etc"
export MONO_GC_PARAMS=nursery-size=4m
export FNA_AUDIO_DISABLE_SOUND=1 # the game's sound does not go through FNA
[ -f "$app/no_sound.txt" ] && export MIYOO_AUDIO=0 # make this file to play without sound
if [ -z "$MIYOO_AUDIO" ] && ! pidof audioserver > /dev/null; then
    s=/mnt/SDCARD/.tmp_update/script/start_audioserver.sh
    echo "the sound server is not running; start script: $([ -f $s ] && echo yes || echo no)"
    [ -f $s ] && sh $s > /dev/null 2>&1
fi
[ -f "$app/hide_fps.txt" ] && export FNA3D_FPS=0 # make this file to hide the frame counter
cd "$app/game" || exit 1

# Set aside dialogue left on the card by an older version: every file here takes memory while playing.
if [ -s "$app/runtime/languages.txt" ]; then
    for f in Content/Dialog/*.txt; do
        [ -f "$f" ] || continue
        if ! grep -qxF "${f##*/}" "$app/runtime/languages.txt"; then
            mv "$f" "$f.unused"
            [ -f "$f.export" ] && mv "$f.export" "$f.export.unused"
        fi
    done
fi

# Memory that does not fit goes to a file on the slow card. Make Linux prefer dropping file copies to that, and if it can
# keep compressed memory in RAM, let it do that first. Both are put back when the game ends.
vm=/proc/sys/vm/swappiness
old=$(cat $vm 2> /dev/null)
zram=
# When the game needs 4 KB of its code or artwork, Linux reads the 128 KB around it. The card takes 7 ms for that, and the
# rest pushes other code out of memory. Pieces of 32 KB take 2 ms.
ahead=/sys/block/mmcblk0/queue/read_ahead_kb
ahead_old=$(cat $ahead 2> /dev/null)
undo() {
    [ -n "$ahead_old" ] && echo "$ahead_old" > $ahead
    ahead_old=
    [ -e /sys/class/gpio/gpio48/value ] && echo 1 > /sys/class/gpio/gpio48/value # vibration off
    [ -n "$zram" ] && swapoff /dev/zram0 2> /dev/null && echo 1 > /sys/block/zram0/reset
    zram=
    [ -n "$old" ] && echo "$old" > $vm
    old=
}
trap undo EXIT
trap 'exit 143' INT TERM HUP
[ -n "$old" ] && echo 20 > $vm
if [ ! -e /sys/block/zram0 ]; then modprobe zram 2> /dev/null; fi
if [ -e /sys/block/zram0/disksize ] && ! grep -q zram0 /proc/swaps && [ "$(cat /sys/block/zram0/disksize)" = 0 ]; then
    echo 25165824 > /sys/block/zram0/disksize && mkswap /dev/zram0 > /dev/null 2>&1 && swapon -p 100 /dev/zram0 2> /dev/null && zram=1
fi
echo "swappiness $old -> $(cat $vm 2> /dev/null); compressed memory: ${zram:-not available}; page map: $([ -r /proc/self/pagemap ] && echo yes || echo no)"
cat /proc/swaps

# Bring the game's code and main artwork into memory now, instead of from the slow card in the middle of a level.
rm -f "$HOME/warm.dat" "$HOME/code.dat" # from older versions
set -- "${1:-Celeste.exe}" Celeste.exe.so FNA.dll.so
exe=$1
shift
cat "$@" art/Content/Graphics/Atlases/Gameplay0.mtx > /dev/null 2>&1 &
[ -n "$ahead_old" ] && echo 32 > $ahead
echo "card reads: $ahead_old KB -> $(cat $ahead 2> /dev/null) KB; kept free: $(cat /proc/sys/vm/min_free_kbytes) KB; $(grep -E '^(MemFree|Cached):' /proc/meminfo | tr -s ' \n' ' ')"
export MONO_LOG_LEVEL=info MONO_LOG_MASK=gc # memory clean-ups, for the log: only those that stop the game for 20 ms or more
{
    "$app/runtime/bin/ld-linux-armhf.so.3" --library-path "$app/runtime/bin" "$app/runtime/bin/mono-sgen" "$exe"
    echo "exit code: $?"
} 2>&1 | grep -vE '^Mono: GC_(MAJOR_SWEEP|MINOR.* stw 1?[0-9]\.)'
grep -E '^(MemAvailable|SwapFree):' /proc/meminfo
for f in errorLog.txt "$HOME/errorLog.txt"; do [ -f "$f" ] && { echo "--- $f"; tail -n 60 "$f"; }; done
sync
