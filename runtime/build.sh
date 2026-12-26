#!/bin/bash
# Builds the native libraries for the Miyoo Mini. Usage: runtime/build.sh OUT_DIR SILENT_FMOD_SOURCE_DIR MONO_DIR [silent]
set -euo pipefail
out=$(realpath -m "$1")
fmod=$(realpath "$2")
mono=$(realpath "$3")
cd "$(dirname "$0")"
mkdir -p "$out"
zig=${ZIG:-$(command -v zig || find /usr/local/lib -path '*/ziglang/zig' -type f 2> /dev/null | head -1)}
if [ -z "$zig" ]; then echo "need zig" >&2; exit 1; fi
# nodelete: at exit Mono unloads libraries, which must not happen while their threads run
lib() { # name, sources...
    local name=$1
    shift
    local flags=(-target arm-linux-gnueabihf.2.28 -mcpu=cortex_a7 -std=gnu11 -O3 -Wall -Wextra -fvisibility=hidden -shared -fPIC -Wl,-soname,"$name" -Wl,-z,nodelete)
    "$zig" cc "${flags[@]}" -s "$@" -o "$out/$name" -lm -lpthread
    if [ -n "${SYMBOLS:-}" ]; then "$zig" cc "${flags[@]}" "$@" -o "$SYMBOLS/$name" -lm -lpthread; fi # for tests/profile.py
}
lib libFNA3D.so.0 fna3d.c raster.c
lib libSDL2-2.0.so.0 sdl2_min.c
lib libfmod.so.10 "$fmod/fmod.c"
if [ "${4:-}" = silent ]; then lib libfmodstudio.so.10 "$fmod/fmodstudio.c"
else
    lib libfmodstudio.so.10 "$fmod/fmodstudio.c" -ffast-math audio.c
    # runs outside Mono's own C library, with the one that is on the device
    "$zig" cc -target arm-linux-gnueabihf.2.28 -mcpu=cortex_a7 -std=gnu11 -O2 -Wall -Wextra -s player.c -o "$out/player" -lm
fi
lib libfmod_SDL.so "$fmod/fmod_SDL.c"
# libmono-native links to Kerberos for network logins, which nothing here uses: provide stubs that report failure
t=$(mktemp -d)
python3 ../tools/gss_stub.py "$mono/bin/libmono-native.so" "$t/gss.c" "$t/gss.map"
lib libgssapi_krb5.so.2 -nostdlib -Wl,--version-script="$t/gss.map" -fvisibility=default "$t/gss.c"
