"""Download the build tools and Mono for ARM, check them, and unpack them. Nothing is installed on the system.

Usage: fetch_tools.py DOWNLOAD_DIR WORK_DIR
Reads downloads.json: every file has a fixed version and checksum. Files already in DOWNLOAD_DIR are used if intact.
Writes WORK_DIR/zig/zig, WORK_DIR/qemu, WORK_DIR/vgmstream (only for x86 computers), WORK_DIR/compiler/*.{exe,dll} and WORK_DIR/runtime/{bin,lib,etc}.
"""
import hashlib
import io
import json
import pathlib
import platform
import shutil
import sys
import tarfile
import time
import urllib.request
import zipfile

LIBS = ["ld-linux-armhf.so.3", "libc.so.6", "libm.so.6", "libdl.so.2", "libpthread.so.0", "librt.so.1",
        "libgcc_s.so.1", "libz.so.1"]
CONFIG = """<configuration>
  <dllmap dll="System.Native" target="libmono-native.so"/>
  <dllmap dll="MonoPosixHelper" target="libMonoPosixHelper.so"/>
  <dllmap dll="libc" target="libc.so.6"/>
</configuration>
"""


MACHINES = {"x86_64": "x86_64", "amd64": "x86_64", "aarch64": "aarch64", "arm64": "aarch64"}


def digest(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def fetch(item, folder):
    dest = folder / item["file"]
    if dest.is_file() and digest(dest) == item["sha256"]:
        return dest
    part, problems = folder / (item["file"] + ".part"), []
    for url in item["urls"] * 2:
        try:
            request = urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0"})
            with urllib.request.urlopen(request, timeout=60) as r, open(part, "wb") as f:
                shutil.copyfileobj(r, f, 1 << 20)
            if digest(part) == item["sha256"]:
                part.replace(dest)
                return dest
            problems.append(f"{url}: the file is not the expected one (wrong checksum)")
        except OSError as e:
            problems.append(f"{url}: {e}")
            time.sleep(1)
    part.unlink(missing_ok=True)
    sys.exit(f"cannot download {item['file']}:\n  " + "\n  ".join(dict.fromkeys(problems)))


def unpack_tar(stream, out):
    """The archives are checked against fixed checksums, but still never write outside the folder."""
    out = out.resolve()
    with tarfile.open(fileobj=stream) as t:
        for m in t:
            if m.name in (".", "./"):
                continue
            dest = out / m.name
            parent = dest.parent.resolve()
            if dest.name == ".." or (parent != out and out not in parent.parents):
                sys.exit(f"unexpected path in archive: {m.name}")
            if m.isdir():
                dest.mkdir(parents=True, exist_ok=True)
                continue
            dest.parent.mkdir(parents=True, exist_ok=True)
            if m.issym():
                target = out / m.linkname.lstrip("/") if m.linkname.startswith("/") else m.linkname
                if not dest.is_symlink():
                    dest.symlink_to(target)
            elif m.isfile() or m.islnk():
                with t.extractfile(m) as src, open(dest, "wb") as f:
                    shutil.copyfileobj(src, f, 1 << 20)
                dest.chmod(m.mode & 0o755 | 0o600)


def unpack_deb(path, out):
    """A .deb is an ar archive that holds data.tar.xz."""
    d, pos = path.read_bytes(), 8
    if d[:8] != b"!<arch>\n":
        sys.exit(f"not a Debian package: {path}")
    while pos < len(d):
        name, size = d[pos:pos + 16].decode().strip().rstrip("/"), int(d[pos + 48:pos + 58])
        pos += 60
        if name.startswith("data.tar"):
            return unpack_tar(io.BytesIO(d[pos:pos + size]), out)
        pos += size + size % 2
    sys.exit(f"no files in package: {path}")


def pick(root, pattern, dest):
    hits = sorted(p for p in root.rglob(pattern) if p.is_file())
    if not hits:
        sys.exit(f"not found in packages: {pattern}")
    dest.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(hits[0].resolve(), dest)  # the SD card is FAT: no symbolic links


def main(downloads, work):
    downloads, work = pathlib.Path(downloads), pathlib.Path(work)
    downloads.mkdir(parents=True, exist_ok=True)
    machine = MACHINES.get(platform.machine().lower())
    if sys.platform != "linux" or not machine:
        sys.exit(f"this needs 64-bit Linux or WSL on x86 or ARM, not {sys.platform} {platform.machine()}")
    items = [i for i in json.loads(pathlib.Path(__file__).with_name("downloads.json").read_text())
             if i.get("machine", machine) == machine]
    print(f"      {len(items)} files, {sum(i['size'] for i in items) / 2**20:.0f} MB", flush=True)
    roots = {}
    for item in items:
        path = fetch(item, downloads)
        root = roots.setdefault(item["use"], work / "unpacked" / item["use"])
        root.mkdir(parents=True, exist_ok=True)
        if path.suffix == ".deb":
            unpack_deb(path, root)
        elif path.suffix == ".zip":  # one program
            with zipfile.ZipFile(path) as z:
                (root / "vgmstream-cli").write_bytes(z.read("vgmstream-cli"))
        else:
            with open(path, "rb") as f:
                unpack_tar(f, root)
    next(roots["zig"].iterdir()).rename(work / "zig")
    pick(roots["qemu"], "qemu-arm-static", work / "qemu")
    (work / "qemu").chmod(0o755)
    if "vgmstream" in roots:
        pick(roots["vgmstream"], "vgmstream-cli", work / "vgmstream")
        (work / "vgmstream").chmod(0o755)
    pick(roots["compiler"], "mcs.exe", work / "compiler/mcs.exe")
    pick(roots["compiler"], "Mono.Cecil.dll", work / "compiler/Mono.Cecil.dll")

    mono, out = roots["runtime"], work / "runtime"
    pick(mono, "mono-sgen", out / "bin/mono-sgen")
    pick(mono, "libmono-native.so*", out / "bin/libmono-native.so")
    pick(mono, "libMonoPosixHelper.so*", out / "bin/libMonoPosixHelper.so")
    for so in LIBS:
        pick(mono, so, out / "bin" / so)
    for name in ("ld-linux-armhf.so.3", "mono-sgen"):
        (out / "bin" / name).chmod(0o755)  # QEMU refuses to start them otherwise
    (out / "lib").mkdir()
    dlls = {}
    for p in sorted(mono.rglob("*.dll")):
        if p.exists():
            dlls.setdefault(p.name, p.resolve())
    for name, p in dlls.items():
        shutil.copyfile(p, out / "lib" / name)
    (out / "etc/mono").mkdir(parents=True)
    (out / "etc/mono/config").write_text(CONFIG)
    shutil.rmtree(work / "unpacked")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(*sys.argv[1:])
