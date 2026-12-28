#!/bin/bash
# Builds and tests the renderer on this PC, then under ARM emulation when Zig and QEMU are available.
# Usage: tests/run.sh [GAME_DIR [AUDIO_DIR]]
#   GAME_DIR adds a check that its effect files can be read; AUDIO_DIR (events.bin and sounds.bin) the sound player.
set -euo pipefail
cd "$(dirname "$0")/.."
t=$(mktemp -d)
gcc -std=gnu11 -O2 -Wall -Wextra tools/texconv.c -o "$t/texconv"
python3 - "$t" <<'P'
import struct, sys, numpy as np
sys.path.insert(0, "tests")
from pixels import write_data
import pathlib
t = pathlib.Path(sys.argv[1]); rng = np.random.default_rng(1); w, h = 300, 200
px = np.zeros((h, w, 4), np.uint8); px[..., 3] = 255
px[:64, :64, :3] = rng.integers(0, 4, (64, 64, 1)) * 60                    # few colours
px[:64, 64:192, :3] = np.stack(np.meshgrid(np.arange(64, 192), np.arange(64)), -1)[..., [0, 1, 1]] // 9 * 5
px[64:128, :256, :3] = rng.integers(0, 256, (64, 256, 3))                  # noise: raw tiles
px[128:192, :64] = 0                                                       # empty
px[128:192, 64:128] = (10, 20, 30, 255)                                    # solid
px[100:200, 200:, 3] = rng.integers(0, 256, (100, 100))
px[128:192, 128:192, 3] = rng.integers(0, 2, (64, 64)) * 255                # cut out: clear or solid
write_data(px, t / "pattern.data")
a = px[..., 3:].astype(np.uint32); c = px.astype(np.uint32); c[..., :3] = (c[..., :3] * a + 127) // 255
c.astype(np.uint8).tofile(t / "pattern.raw")
px = np.zeros((256, 256, 4), np.uint8); px[..., 3] = 255
px[:, ::2, 0] = 255; px[:, 128::2, 1:3] = 255                              # stripes, red then white
write_data(px, t / "stripes.data"); (t / "stripes.ref").write_text(f"MTXREF1 {t}/stripes.mtx\n")
(t / "pattern.ref").write_text(f"MTXREF1 {t}/pattern.mtx\n")
P
"$t/texconv" "$t/pattern.data" "$t/pattern.mtx"
"$t/texconv" "$t/stripes.data" "$t/stripes.mtx"
export STRIPES=$t/stripes.ref
fx=()
if [ $# -gt 0 ]; then fx=("$1"/Content/Effects/*.xnb); fi
tiles=("$t/pattern.mtx" "$t/stripes.mtx")
if [ $# -gt 0 ]; then "$t/texconv" "$1/Content/Graphics/Atlases/Gameplay0.data" "$t/atlas.mtx"; tiles=("$t/atlas.mtx" "${tiles[@]}"); fi
src="runtime/fna3d.c runtime/raster.c tests/fna3d_test.c"
echo "== PC, with memory checks"
gcc -std=gnu11 -g -O1 -fsanitize=address,undefined -fno-sanitize=alignment -Wall -Wextra $src -o "$t/pc" -lm -lpthread
FNA3D_FB=0 ASAN_OPTIONS=detect_leaks=0 "$t/pc" "$t/pattern.ref" "$t/pattern.raw" 300 200 ${fx[@]+"${fx[@]}"}
for check in address,undefined thread; do
    gcc -std=gnu11 -g -O1 -U_FORTIFY_SOURCE -fsanitize=$check -fno-sanitize=alignment -Wall -Wextra -Wl,--wrap=open,--wrap=open64,--wrap=ioctl \
        runtime/fna3d.c runtime/raster.c tests/screen_test.c -o "$t/screen" -lm -lpthread
    for hide in '' FNA3D_FPS=0; do
        env $hide ASAN_OPTIONS=detect_leaks=0 timeout 120 setarch -R "$t/screen" 2>&1 | grep -v 'FNA3D:\|FRAMES\|SLOW'
    done
done
stream() { # program prefix...: the same drawing calls must give the same pictures in every mode
    local seed mode sum first
    for seed in 1 2 3; do
        first=
        for mode in "1 1" "0 1" "1 0" "0 0"; do
            set -- "$@"
            sum=$(FNA3D_FB=0 FNA3D_THREAD=${mode% *} FNA3D_FLAT=${mode#* } ASAN_OPTIONS=detect_leaks=0 "$@" "$t/pattern.ref" $seed 2> "$t/err") || { echo "$sum"; head -40 "$t/err"; return 1; }
            grep -E 'ERROR|WARNING|runtime error' "$t/err" && return 1
            [ -z "$first" ] && first=$sum
            [ "$sum" = "$first" ] || { echo "FAIL: thread/flat $mode differs: $sum, expected $first"; return 1; }
        done
    done
    echo "random streams agree"
}
scene() { # program prefix...: a 3D picture drawn in pieces must equal one drawn at once
    export FNA3D_FB=0 ASAN_OPTIONS=detect_leaks=0
    FNA3D_SPLIT=0 "$@" "$t/pattern.ref" write "$t/hashes" 2> "$t/err" || { cat "$t/err"; return 1; }
    EXPECT_LATE=1 "$@" "$t/pattern.ref" check "$t/hashes" 2> "$t/err" || { grep -v 'FRAMES\|SLOW' "$t/err" | head -40; return 1; }
    ! grep -E 'ERROR|WARNING|runtime error' -A 30 "$t/err" || return 1
}
for check in address,undefined thread; do
    gcc -std=gnu11 -g -O1 -fsanitize=$check -fno-sanitize=alignment -Wall -Wextra runtime/fna3d.c runtime/raster.c tests/stream_test.c -o "$t/stream" -lm -lpthread
    stream setarch -R "$t/stream"
    gcc -std=gnu11 -g -O1 -fsanitize=$check -fno-sanitize=alignment -Wall -Wextra runtime/fna3d.c runtime/raster.c tests/scene_test.c -o "$t/scene" -lm -lpthread
    scene setarch -R "$t/scene"
done
grid() { # name, program prefix...: scenery drawn in pieces must look the same as tile by tile, on both processors
    local name=$1 mode sum
    shift
    for mode in 1 0; do
        sum=$(FNA3D_FB=0 FNA3D_THREAD=$mode ASAN_OPTIONS=detect_leaks=0 "$@" "$t/pattern.ref" 2> "$t/err") || { echo "$sum"; head -40 "$t/err"; return 1; }
        ! grep -E 'ERROR|WARNING|runtime error' -A 30 "$t/err" || return 1
        [ -f "$t/grid.sum" ] || echo "$sum" > "$t/grid.sum"
        [ "$sum" = "$(cat "$t/grid.sum")" ] || { echo "FAIL: $name differs: $sum, expected $(cat "$t/grid.sum")"; return 1; }
    done
    echo "$name: $sum; $(grep '^grid:' "$t/err")"
}
for check in address,undefined thread; do
    gcc -std=gnu11 -g -O1 -fsanitize=$check -fno-sanitize=alignment -Wall -Wextra runtime/fna3d.c runtime/raster.c tests/grid_test.c -o "$t/grid" -lm -lpthread
    grid "$check" setarch -R "$t/grid"
done
gcc -std=gnu11 -g -O1 -fsanitize=address,undefined -fno-sanitize=alignment -Wall -Wextra tests/tile_test.c -o "$t/tiles" -lm
ASAN_OPTIONS=detect_leaks=0 "$t/tiles" "${tiles[@]}"
gcc -std=gnu11 -g -O1 -fsanitize=address,undefined -fno-sanitize=alignment -Wall -Wextra tests/strip_test.c -o "$t/strips" -lm
ASAN_OPTIONS=detect_leaks=0 "$t/strips" "$t/pattern.mtx"
for check in address,undefined thread; do # art that comes late from the card, and buttons pressed while the game stands still
    gcc -std=gnu11 -g -O1 -fsanitize=$check -fno-sanitize=alignment -Wall -Wextra -Wl,--wrap=mincore,--wrap=madvise runtime/fna3d.c runtime/raster.c tests/card_test.c -o "$t/card" -lm -lpthread
    for mode in 0 1; do
        FNA3D_FB=0 FNA3D_THREAD=$mode ASAN_OPTIONS=detect_leaks=0 timeout 120 setarch -R "$t/card" "$t/pattern.ref" 2> "$t/err" || { grep -v 'FRAMES\|SLOW' "$t/err" | head -40; exit 1; }
        ! grep -E 'ERROR|WARNING|runtime error' -A 30 "$t/err" || exit 1
    done
    grep '^card:' "$t/err" || true
    gcc -std=gnu11 -g -O1 -fsanitize=$check -Wall -Wextra tests/input_test.c -o "$t/input" -lpthread
    rm -f "$t/buttons"
    timeout 60 setarch -R "$t/input" "$t"
done
if [ $# -gt 1 ]; then
    echo "== sound"
    gcc -std=gnu11 -O2 -Wall -Wextra runtime/player.c -o "$t/player" -lm
    for check in address,undefined thread; do
        gcc -std=gnu11 -g -O1 -U_FORTIFY_SOURCE -fsanitize=$check -Wall -Wextra tests/audio_test.c -o "$t/sound" -lm -lpthread
        if [ $check != thread ]; then "$t/sound" "$2" | grep -v '^silent:'; fi # some need values that only the game sets
        MIYOO_PLAYER=$t/player MIYOO_DSP=$t/sound.raw setarch -R "$t/sound" "$2" live 10
    done
    [ -s "$t/sound.raw" ]
fi
zig=${ZIG:-$(command -v zig || find /usr/local/lib -path '*/ziglang/zig' -type f 2> /dev/null | head -1)}
if [ -n "$zig" ] && command -v qemu-arm-static > /dev/null; then
    echo "== ARM, emulated"
    "$zig" cc -target arm-linux-musleabihf -mcpu=cortex_a7 -std=gnu11 -O3 -static -Wall -Wextra $src -o "$t/arm" -lm -lpthread
    FNA3D_FB=0 qemu-arm-static -cpu cortex-a7 "$t/arm" "$t/pattern.ref" "$t/pattern.raw" 300 200 ${fx[@]+"${fx[@]}"} | grep -v '|'
    "$zig" cc -target arm-linux-musleabihf -mcpu=cortex_a7 -std=gnu11 -O3 -static -Wall -Wextra runtime/fna3d.c runtime/raster.c tests/stream_test.c -o "$t/stream-arm" -lm -lpthread
    stream qemu-arm-static -cpu cortex-a7 "$t/stream-arm"
    "$zig" cc -target arm-linux-musleabihf -mcpu=cortex_a7 -std=gnu11 -O3 -static -Wall -Wextra runtime/fna3d.c runtime/raster.c tests/scene_test.c -o "$t/scene-arm" -lm -lpthread
    scene qemu-arm-static -cpu cortex-a7 "$t/scene-arm"
    "$zig" cc -target arm-linux-musleabihf -mcpu=cortex_a7 -std=gnu11 -O3 -static -Wall -Wextra runtime/fna3d.c runtime/raster.c tests/grid_test.c -o "$t/grid-arm" -lm -lpthread
    "$zig" cc -target arm-linux-musleabihf -mcpu=cortex_a7 -std=gnu11 -O3 -static -Wall -Wextra tests/tile_test.c -o "$t/tiles-arm" -lm
    qemu-arm-static -cpu cortex-a7 "$t/tiles-arm" "${tiles[@]}"
    "$zig" cc -target arm-linux-musleabihf -mcpu=cortex_a7 -std=gnu11 -O3 -static -Wall -Wextra tests/strip_test.c -o "$t/strips-arm" -lm
    qemu-arm-static -cpu cortex-a7 "$t/strips-arm" "$t/pattern.mtx"
    grid ARM qemu-arm-static -cpu cortex-a7 "$t/grid-arm"
fi
