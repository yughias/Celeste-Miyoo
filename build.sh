#!/bin/bash
# Usage: ./build.sh /path/to/your/Celeste [--language NAME] [--audio-24khz] [--audio-mono] [--no-audio] [--keep-downloads]
# Needs the DRM-free Linux build of the game, and Linux or WSL with Python 3. Downloads everything else (about 120 MB),
# installs nothing, and removes it all at the end. Your copy of the game is only read, and none of it is run.
# Makes dist/celeste-miyoo.zip: extract it onto the root of the Onion SD card, then run "Import ports" in the Ports list
# once. It contains files from your copy of the game, so keep it for yourself.
# Recommended: ./build.sh /path/to/your/Celeste --audio-24khz --audio-mono
#   --language NAME     add a language to English, for example Italian or "Brazilian Portuguese", or all of them: all
#   --audio-24khz       smaller sound files, slightly duller (640 MB become about 480)
#   --audio-mono        half the size again; the Miyoo's speaker is mono, so only headphones show it (both: about 250 MB)
#   --no-audio          leave the sound out
#   --keep-downloads    keep the downloaded files in downloads/ for the next build
set -euo pipefail
usage() { sed -n '2,/^set/s/^# //p' "$0"; exit 2; }
game= language=english keep= audio=1 rate=32000 mix=stereo
while [ $# -gt 0 ]; do
    case $1 in
    --language) [ $# -gt 1 ] || usage; language=$2; shift ;;
    --keep-downloads) keep=1 ;;
    --audio-24khz) rate=24000 ;;
    --audio-mono) mix=mono ;;
    --no-audio) audio= ;;
    -*) usage ;;
    *) [ -z "$game" ] || usage; game=$1 ;;
    esac
    shift
done
[ -n "$game" ] || usage
[ -d "$game" ] || { echo "no such folder: $game" >&2; exit 1; }
game=$(realpath "$game")
cd "$(dirname "$(realpath "$0")")"
command -v python3 > /dev/null || { echo "Python 3 is needed. Install it with your system's package manager." >&2; exit 1; }
python3 -c 'import sys, lzma, zlib, ssl; sys.exit(sys.version_info < (3, 8))' || { echo "Python 3.8 or newer with lzma, zlib and ssl is needed." >&2; exit 1; }

out=$PWD/dist/celeste-miyoo.zip
work=$(mktemp -d "${TMPDIR:-/var/tmp}/celeste-miyoo.XXXXXX")
cleanup() {
    local code=$?
    trap '' INT TERM HUP
    cd /
    rm -rf "$work" "${out%.zip}.partial"
    [ $code = 0 ] || echo "the build stopped; temporary files were removed" >&2
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM HUP
free=$(df -Pk "$work" | awk 'NR == 2 { print int($4 / 1024) }')
need=1500
[ -z "$audio" ] || need=2200
[ "$free" -ge $need ] || { echo "$need MB of free space is needed in $(dirname "$work"), which has $free MB. Set TMPDIR to use another folder." >&2; exit 1; }
mkdir "$work/tmp"
export TMPDIR=$work/tmp HOME=$work/tmp PYTHONDONTWRITEBYTECODE=1 ZIG_GLOBAL_CACHE_DIR=$work/zig-cache ZIG_LOCAL_CACHE_DIR=$work/zig-cache
export ZIG=$work/zig/zig QEMU=$work/qemu
unset LD_PRELOAD LD_LIBRARY_PATH MONO_PATH
# For development: SYMBOLS=FOLDER ./build.sh ... keeps libraries with function names there
if [ -n "${SYMBOLS:-}" ]; then mkdir -p "$SYMBOLS"; SYMBOLS=$(realpath "$SYMBOLS"); export SYMBOLS; fi

echo "[1/5] checking the game copy"
game=$(python3 tools/package.py check "$game")
python3 tools/package.py language "$game" "$language"
echo "[2/5] downloading tools"
downloads=$work/downloads
if [ -n "$keep" ]; then downloads=$PWD/downloads; fi
python3 tools/fetch_tools.py "$downloads" "$work"
runtime=$work/runtime
echo "[3/5] converting art"
"$ZIG" cc -std=gnu11 -O2 -Wall -Wextra tools/texconv.c -o "$work/texconv"
python3 tools/convert_textures.py "$game" "$work/assets" "$work/texconv"
if [ -n "$audio" ] && [ ! -x "$work/vgmstream" ]; then
    echo "      no sound: the decoder is only available for x86 computers"
    audio=
fi
if [ -n "$audio" ]; then
    echo "      converting sound (a few minutes)"
    "$ZIG" cc -std=gnu11 -O2 -Wall -Wextra tools/audioconv.c -o "$work/audioconv" -lm
    python3 tools/convert_audio.py "$game/Content/FMOD/Desktop" "$work/assets/audio" $rate $mix "$work/audioconv" "$work/vgmstream"
fi
echo "[4/5] building the runtime"
python3 tools/make_silent_fmod.py "$game/Celeste.exe" "$work/fmod" > /dev/null
bash runtime/build.sh "$runtime/bin" "$work/fmod" "$runtime" $([ -n "$audio" ] || echo silent)
cp app/start.sh "$runtime/"
echo "      adjusting and translating the game's code (a few minutes; none of it is run)"
mono() { # runs only the C# compiler and our own patch tool, on the emulated ARM processor
    MONO_PATH="$runtime/lib:$work/compiler" MONO_CFG_DIR="$runtime/etc" \
        "$QEMU" -cpu cortex-a7 "$runtime/bin/ld-linux-armhf.so.3" --library-path "$runtime/bin" "$runtime/bin/mono-sgen" "$@"
}
code=$work/code
mkdir "$code"
cp "$game/FNA.dll" "$code/"
python3 tools/patch_loader.py "$game/Celeste.exe" "$code/Celeste.exe"
compile() { mono "$work/compiler/mcs.exe" -noconfig -nostdlib -optimize+ -r:"$runtime/lib/mscorlib.dll" -r:"$runtime/lib/System.dll" -r:"$runtime/lib/System.Core.dll" "$@"; }
compile -target:library -out:"$code/MiyooHelper.dll" -r:"$code/Celeste.exe" -r:"$code/FNA.dll" runtime/Miyoo{Helper,Time,Tiles,View,Water,Tentacles}.cs
compile -out:"$work/patch_game.exe" -r:"$work/compiler/Mono.Cecil.dll" tools/patch_game.cs
mono "$work/patch_game.exe" "$code/Celeste.exe" "$code/MiyooHelper.dll" "$work/patched.exe"
mv "$work/patched.exe" "$code/Celeste.exe"
bash tools/precompile.sh "$runtime" "$code" "$runtime"/lib/{mscorlib,System,System.Core,System.Xml}.dll "$code"/{FNA.dll,MiyooHelper.dll,Celeste.exe}
echo "[5/5] packing"
python3 tools/package.py pack "$game" "$work/assets" app "$runtime" "$code" "$out" "$language"
echo "created $out"
