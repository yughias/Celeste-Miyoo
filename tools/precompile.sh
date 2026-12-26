#!/bin/bash
# Translate .NET assemblies to ARM machine code ahead of time, so Mono need not compile them while playing.
# The compiler (Mono itself, under QEMU) reads the assemblies; none of their code runs.
# Usage: precompile.sh RUNTIME_DIR SEARCH_DIR ASSEMBLY...     writes ASSEMBLY.so next to each file
set -euo pipefail
rt=$(realpath "$1"); search=$(realpath "$2"); shift 2
zig=${ZIG:-$(command -v zig || find /usr/local/lib -path '*/ziglang/zig' -type f 2> /dev/null | head -1)}
qemu=${QEMU:-qemu-arm-static}
one() {
    local f=$1 t
    t=$(mktemp -d)
    if ! MONO_PATH="$rt/lib:$search" MONO_CFG_DIR="$rt/etc" HOME="$t" "$qemu" -cpu cortex-a7 "$rt/bin/ld-linux-armhf.so.3" --library-path "$rt/bin" \
        "$rt/bin/mono-sgen" --debug --aot=asmonly,outfile="$t/a.s" "$f" > "$t/log" 2>&1 || [ ! -s "$t/a.s" ]; then
        echo "cannot precompile $(basename "$f"):" >&2; tail -5 "$t/log" >&2; return 1
    fi
    # Mono leaves out the hard-float marker; without it the ARM loader refuses the library
    { echo '.eabi_attribute 28, 1'; cat "$t/a.s"; } > "$t/b.s"
    "$zig" cc -target arm-linux-gnueabihf.2.28 -mcpu=cortex_a7 -shared -nostdlib -s "$t/b.s" -o "$f.so"
    # for tests/profile.py: the same library with the names of its functions
    if [ -n "${SYMBOLS:-}" ]; then "$zig" cc -target arm-linux-gnueabihf.2.28 -mcpu=cortex_a7 -shared -nostdlib "$t/b.s" -o "$SYMBOLS/$(basename "$f").so"; fi
    echo "$(basename "$f"): $(($(stat -c %s "$f.so") / 1024)) KB, $(grep -o 'Compiled[^,]*' "$t/log" | head -1)"
}
for f in "$@"; do one "$f"; done
