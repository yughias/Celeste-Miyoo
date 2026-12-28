"""Names the functions in a profile.txt from the Miyoo. Usage: profile.py profile.txt SYMBOLS_DIR [COUNT]
SYMBOLS_DIR comes from the same build: SYMBOLS=FOLDER ./build.sh ..."""
import bisect, collections, pathlib, struct, sys


def functions(path):
    d = path.read_bytes()
    shoff, = struct.unpack_from("<I", d, 32)
    size, count = struct.unpack_from("<HH", d, 46)
    s = [struct.unpack_from("<10I", d, shoff + i * size) for i in range(count)]
    code = [(x[3], x[4], x[5]) for x in s if x[1] == 1 and x[2] & 4]  # address, offset, size
    out = []
    for x in s:
        if x[1] != 2:
            continue
        names = s[x[6]][4]
        for at in range(x[4], x[4] + x[5], 16):
            name, value, n, info, _, _ = struct.unpack_from("<IIIBBH", d, at)
            if info & 15 == 2 and value:
                end = d.index(b"\0", names + name)
                out.append((value & ~1, n, d[names + name:end].decode()))
    return sorted(out), code


libs, total, lines = {}, collections.Counter(), collections.Counter()
for line in open(sys.argv[1]):
    p = line.split()
    if p[0] == "lost":
        continue
    thread, name, offset, n = p[0], " ".join(p[1:-2]), int(p[-2], 16), int(p[-1])
    if name.startswith("compiled:"):  # Mono has named it already
        name = name.split("_[{")[0]
        libs[name] = None
    path = pathlib.Path(sys.argv[2]) / name
    if name not in libs:
        libs[name] = functions(path) if path.is_file() else None
    label = name
    if libs[name]:
        table, code = libs[name]
        at = next((offset - o + a for a, o, size in code if o <= offset < o + size), offset) + 31  # samples are kept to 32 bytes
        i = bisect.bisect_right(table, (at, 1 << 40, "")) - 1
        if i >= 0:
            label = f"{table[i][2]} [{name}]" if at < table[i][0] + table[i][1] + 32 else f"(calls between functions) [{name}]"
    total[thread] += n
    lines[thread, label] += n
for thread in total:
    print(f"== {thread}: {total[thread]} samples" + (", in the C library, by caller" if thread.endswith("-from") else ", right after a slow frame" if thread.endswith("-slow") else ", while a room is made" if thread.endswith("-making") else ""))
    for (t, label), n in lines.most_common():
        if t == thread and n * 1000 > total[thread] * 2:
            print(f"{n * 100 / total[thread]:5.1f}%  {label}")
