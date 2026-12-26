"""Check a game copy and pack it, with converted art, into a zip for the root of an Onion SD card.

Usage: package.py check GAME_DIR
       package.py language GAME_DIR LANGUAGE
       package.py pack GAME_DIR ASSETS_DIR APP_DIR RUNTIME_DIR CODE_DIR OUT_ZIP LANGUAGE
LANGUAGE is a name from Content/Dialog, or "all". English is always included.
The game's own sound files stay out: ASSETS_DIR/audio holds the converted ones, if sound was wanted.
"""
import pathlib
import struct
import subprocess
import sys
import zipfile
import zlib

NEEDED = ["Celeste.exe", "FNA.dll", "Content/Maps", "Content/Dialog", "Content/Effects",
          "Content/Graphics/Atlases", "Content/FMOD/Desktop"]
# Desktop-only files, and libraries that the ARM runtime replaces
SKIP_DIRS = {"lib", "lib64", "osx", "Backups", "Saves"}
SKIP_NAMES = {"Celeste.bin.x86", "Celeste.bin.x86_64", "Celeste.bin.osx", "FNA3D.dll", "mscorlib.dll",
              "monoconfig", "monomachineconfig", "Celeste.png"}
ROOT = "Roms/PORTS/Games/Celeste/"
STORED = {".bank", ".png", ".bin"}


def find_game(path):
    path = pathlib.Path(path)
    for d in (path, path / "game"):
        if (d / "Celeste.exe").is_file():
            return d
    sys.exit(f"Celeste.exe not found in {path} or {path / 'game'}")


def check(path):
    game = find_game(path)
    missing = [n for n in NEEDED if not (game / n).exists()]
    scan = pathlib.Path(__file__).with_name("scan_exe.py")
    r = subprocess.run([sys.executable, str(scan), str(game / "Celeste.exe"), "/dev/null"], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"cannot read Celeste.exe: {r.stderr.strip()}")
    if "Steamworks.NET: yes" in r.stdout:
        sys.exit("This is the Steam build, which is not supported. Use the DRM-free Linux build from itch.io.")
    if "framework: FNA" not in r.stdout:
        sys.exit("This build does not use FNA. Use the DRM-free Linux build from itch.io.")
    if missing:
        sys.exit("The copy is incomplete, missing: " + ", ".join(missing))
    print(game)


def is_class_library(name):
    """Mono's own libraries must match our runtime, so the copies shipped with the game stay out."""
    return name.endswith(".dll") and name.startswith(("System.", "Mono."))


def dialogue(game, language):
    """The dialogue files to pack. The game loads all it finds, and each one takes memory."""
    names = sorted(p.name for p in (game / "Content/Dialog").glob("*.txt"))
    wanted = {"english.txt", language.lower() + ".txt"}
    keep = [n for n in names if language.lower() == "all" or n.lower() in wanted]
    if "english.txt" not in keep or (language.lower() != "all" and len(keep) != len(wanted)):
        sys.exit(f"language not found: {language}. Available: all, " + ", ".join(n[:-4] for n in names))
    return keep


def small_icon(data):
    """The game's own 512x512 icon at half size for the Ports list, or None if it is not the kind of PNG expected."""
    if data[:8] != b"\x89PNG\r\n\x1a\n" or struct.unpack(">IIBBBBB", data[16:29]) != (512, 512, 8, 6, 0, 0, 0):
        return None
    at, body = 8, b""
    while at + 8 <= len(data):
        n, kind = struct.unpack(">I4s", data[at:at + 8])
        if kind == b"IDAT":
            body += data[at + 8:at + 8 + n]
        at += n + 12
    raw, row, before, out = zlib.decompress(body), 512 * 4, bytearray(512 * 4), b""
    for y in range(512):
        kind, line = raw[y * (row + 1)], bytearray(raw[y * (row + 1) + 1:(y + 1) * (row + 1)])
        for i in range(row):
            a, b, c = line[i - 4] if i > 3 else 0, before[i], before[i - 4] if i > 3 else 0
            near = min((abs(b - c), 0, a), (abs(a - c), 1, b), (abs(a + b - 2 * c), 2, c))[2]
            line[i] = (line[i] + (0, a, b, (a + b) // 2, near)[kind]) & 255
        if y % 2:
            out += b"\0" + b"".join(line[x:x + 4] for x in range(4, row, 8))
        before = line
    chunk = lambda kind, d: struct.pack(">I", len(d)) + kind + d + struct.pack(">I", zlib.crc32(kind + d))
    return data[:8] + chunk(b"IHDR", struct.pack(">IIBBBBB", 256, 256, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(out, 9)) + chunk(b"IEND", b"")


def pack(game, assets, app, runtime, code, out, language):
    game, assets, out = find_game(game), pathlib.Path(assets), pathlib.Path(out)
    converted = {p.relative_to(assets).with_suffix("") for p in assets.rglob("*.mtx")}
    if not converted:
        sys.exit(f"no converted art in {assets}")
    files, texts, keep = {}, {}, dialogue(game, language)
    texts["runtime/languages.txt"] = "".join(n + "\n" for n in keep).encode()
    for p in sorted(game.rglob("*")):
        rel = p.relative_to(game)
        if not p.is_file() or rel.parts[0] in SKIP_DIRS or rel.name in SKIP_NAMES or rel.suffix == ".pdb" \
                or (len(rel.parts) == 1 and is_class_library(rel.name)):
            continue
        if rel.suffix in (".data", ".png") and rel.with_suffix("") in converted:
            continue
        if rel.suffix == ".bank":
            continue
        if rel.parent.as_posix() == "Content/Dialog" and rel.name.replace(".export", "") not in keep:
            continue
        files["game/" + rel.as_posix()] = p
    for name in ("Celeste.exe", "Celeste.exe.so", "FNA.dll", "FNA.dll.so", "MiyooHelper.dll", "MiyooHelper.dll.so"):  # adjusted copy and its ARM code
        files["game/" + name] = pathlib.Path(code) / name
    for p in sorted(assets.rglob("*.mtx")):
        rel = p.relative_to(assets)
        files["game/art/" + rel.as_posix()] = p
        original = next(rel.with_suffix(e) for e in (".data", ".png") if (game / rel.with_suffix(e)).is_file())
        texts["game/" + original.as_posix()] = f"MTXREF1 art/{rel.as_posix()}\n".encode()
    for p in sorted((*assets.rglob("*.meta"), *assets.rglob("*.fnt"))):  # where sprites and letters are on the new sheets
        name = "game/" + p.relative_to(assets).as_posix()
        if name not in files:
            sys.exit(f"unexpected converted file: {name}")
        files[name] = p
    for name in ("events.bin", "sounds.bin"):
        if (assets / "audio" / name).is_file():
            files["game/audio/" + name] = assets / "audio" / name
    for p in sorted(pathlib.Path(runtime).rglob("*")):
        if p.is_file():
            files["runtime/" + p.relative_to(runtime).as_posix()] = p
    for need in ("bin/mono-sgen", "bin/libFNA3D.so.0", "bin/libSDL2-2.0.so.0", "bin/libfmodstudio.so.10", "lib/mscorlib.dll", "start.sh"):
        if "runtime/" + need not in files:
            sys.exit(f"runtime is incomplete: {need}")
    tmp = out.with_suffix(".partial")
    out.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(tmp, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        z.writestr(ROOT + "launch.sh", (pathlib.Path(app) / "launch.sh").read_bytes().replace(b"\r\n", b"\n"))
        z.writestr("Roms/PORTS/Shortcuts/Action/Celeste.port", (pathlib.Path(app) / "Celeste.port").read_bytes().replace(b"\r\n", b"\n"))
        icon = small_icon((game / "Celeste.png").read_bytes()) if (game / "Celeste.png").is_file() else None
        if icon:
            z.writestr("Roms/PORTS/Imgs/Celeste.png", icon)
        for name, body in texts.items():
            z.writestr(ROOT + name, body)
        for name, p in files.items():
            z.write(p, ROOT + name, zipfile.ZIP_STORED if p.suffix in STORED else zipfile.ZIP_DEFLATED)
    with zipfile.ZipFile(tmp) as z:
        bad = z.testzip()
        if bad:
            sys.exit(f"zip check failed at {bad}")
    tmp.replace(out)
    print(f"{len(files) + len(texts)} files, {out.stat().st_size / 2**20:.0f} MB, unpacked "
          f"{sum(p.stat().st_size for p in files.values()) / 2**20:.0f} MB")


if __name__ == "__main__":
    a = sys.argv[1:]
    if len(a) == 2 and a[0] == "check":
        check(a[1])
    elif len(a) == 3 and a[0] == "language":
        print("      languages: " + ", ".join(n[:-4] for n in dialogue(pathlib.Path(a[1]), a[2])))
    elif len(a) == 8 and a[0] == "pack":
        pack(*a[1:])
    else:
        sys.exit(__doc__)
