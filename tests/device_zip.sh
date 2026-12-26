#!/bin/bash
# Packs the renderer test for the Miyoo into dist/miyoo-render-test.zip. Contains generated patterns only.
set -euo pipefail
cd "$(dirname "$0")/.."
t=$(mktemp -d); app=$t/zip/App/RenderTest
mkdir -p "$app" dist
gcc -std=gnu11 -O2 tools/texconv.c -o "$t/texconv"
python3 - "$t" <<'P'
import pathlib, sys, numpy as np
sys.path.insert(0, "tests")
from pixels import write_data
t = pathlib.Path(sys.argv[1]); w, h = 300, 200
y, x = np.mgrid[:h, :w]; px = np.zeros((h, w, 4), np.uint8)
px[..., 0], px[..., 1], px[..., 2], px[..., 3] = x // 16 * 13, y // 16 * 20, 120, 255
px[(x // 4 + y // 4) % 5 == 0, 3] = 0
write_data(px, t / "p.data"); px[px[..., 3] == 0] = 0; px.tofile(t / "zip/App/RenderTest/pattern.raw")
(t / "zip/App/RenderTest/pattern.ref").write_text("MTXREF1 pattern.mtx\n")
P
"$t/texconv" "$t/p.data" "$app/pattern.mtx" > /dev/null
zig=${ZIG:-$(command -v zig || find /usr/local/lib -path '*/ziglang/zig' -type f 2> /dev/null | head -1)}
"$zig" cc -target arm-linux-musleabihf -mcpu=cortex_a7 -std=gnu11 -O3 -static -s runtime/fna3d.c runtime/raster.c tests/fna3d_test.c -o "$app/test" -lm -lpthread
printf '#!/bin/sh\ncd "$(dirname "$0")" || exit 1\nunset LD_PRELOAD\n./test pattern.ref pattern.raw 300 200 > report.txt 2>&1\necho "exit code: $?" >> report.txt\nsync\n' > "$app/launch.sh"
printf '{\n  "label": "Render Test",\n  "icon": "",\n  "iconsel": "",\n  "launch": "launch.sh",\n  "description": "Renderer check and speed test"\n}\n' > "$app/config.json"
(cd "$app" && FNA3D_FB=0 qemu-arm-static -cpu cortex-a7 ./test pattern.ref pattern.raw 300 200 2> /dev/null)
python3 - "$t/zip" dist/miyoo-render-test.zip <<'P'
import pathlib, sys, zipfile
src = pathlib.Path(sys.argv[1])
with zipfile.ZipFile(sys.argv[2], "w", zipfile.ZIP_DEFLATED) as z:
    for p in sorted(src.rglob("*")):
        if p.is_file(): z.write(p, p.relative_to(src))
P
echo "created dist/miyoo-render-test.zip"
