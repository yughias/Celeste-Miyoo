"""Turn the game's sound banks into one event file and one sound file for our player (runtime/audio.c).

Usage: convert_audio.py BANK_DIR OUT_DIR RATE stereo|mono AUDIOCONV VGMSTREAM     (events only: leave out the last two)
RATE is 32000 or 24000 samples per second.
Writes OUT_DIR/events.bin and OUT_DIR/sounds.bin. The layout of events.bin is in TABLES below and in runtime/audio.c.
"""
import collections
import concurrent.futures
import os
import pathlib
import struct
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).parent))
import banks

NONE = banks.NONE
# i: whole number, f: decimal number. "x" and "nx" are the first row and the number of rows in another table.
TABLES = {
    "sound": "iiii",            # block of 256 bytes, samples, channels, channels of the original
    "number": "f",
    "point": "fffi",            # x, y, shape, 1 for a step
    "curve": "ii",              # points
    "mapping": "ii",            # points
    "control": "ii",            # parameter of the event or -1 for the timeline or -2 for an instrument's own fade, curve
    "modulator": "iffffffffff",  # 0 envelope (initial, peak, sustain, attack, hold, decay, release, shapes), 1 random (amount)
    "property": "iiiiiii",      # index, method, mapping, controls, modulators
    "bus": "iiffiiiiiiii",      # name, output, volume, pitch, effects before the fader, after, properties, order, VCAs
    "effect": "iiiiiifii",      # kind, numbers, properties, send target, send level, sidechain targets (numbers)
    "instrument": "iiffiifffffiiiiiiiiffii",
    # kind, sound or event, volume, pitch, loops, flags, chance, delay from, to, seek percent, intensity, trim, output,
    # properties, entries, play order, most at once, wait from, to, parameters
    "entry": "if",              # instrument, weight
    "stub": "ifi",              # parameter of the nested event, value, parameter of this event that it follows or -1
    "box": "iii",               # instrument, start, length
    "zone": "iiff",             # instrument, parameter, start, length
    "jump": "iiiiiiifiiiii",    # start, end, destination, conditions, quantization unit, multiplier, chance, priority, loop, length, fade in, out
    "condition": "iff",         # parameter, from, to
    "parameter": "iffffffiii",  # name, minimum, maximum, default, speed up, down, spare, type, properties
    "tempo": "iiif",            # position, signature, beats per minute
    "sustain": "i",
    "event": "iiiiiiiiiiiiiiiiiiiiiiii",
    # name, flags (1 3D, 2 one-shot, 4 snapshot), snapshot, polyphony, stealing, buses (0 input, 1 master), effects, parameters,
    # boxes, locked boxes, zones, jumps, sustain points, tempo changes, end
    "snapshot": "ifiiii",       # priority, intensity, properties, entries
    "change": "iiif",           # 0 bus or 1 effect, row, property, value
    "vca": "if",                # name, volume
}
EFFECTS = {3: 1, 20: 1, 5: 2, 26: 2, 36: 3, 27: 4, 18: 5, 19: 6, 6: 7, 28: 8, 9: 9}  # 14, the chorus of the music bus, is off
SEND, SIDECHAIN = 10, 11
METHODS_USED = {0, 1, 2, 3, 4}


class Writer:
    def __init__(self):
        self.rows = {k: [] for k in TABLES}
        self.text, self.texts = bytearray(b"\0"), {"": 0}
        self.shared = {}

    def add(self, table, *row):
        if len(row) != len(TABLES[table]):
            raise ValueError(f"{table}: {len(row)} values for {len(TABLES[table])}")
        self.rows[table].append(row)
        return len(self.rows[table]) - 1

    def many(self, table, rows, share=False):
        """Add rows next to each other; return (first, number)."""
        rows = [tuple(r) for r in rows]
        key = (table, tuple(rows))
        if share and key in self.shared:
            return self.shared[key]
        first = len(self.rows[table])
        for r in rows:
            self.add(table, *r)
        if share:
            self.shared[key] = (first, len(rows))
        return first, len(rows)

    def name(self, s):
        if s not in self.texts:
            self.texts[s] = len(self.text)
            self.text += s.encode() + b"\0"
        return self.texts[s]

    def save(self, path, rate):
        head, body, at = b"", b"", 12 + 8 * (len(TABLES) + 1)
        for k, form in TABLES.items():
            data = b"".join(struct.pack("<" + form, *r) for r in self.rows[k])
            head += struct.pack("<II", at + len(body), len(self.rows[k]))
            body += data
        head += struct.pack("<II", at + len(body), len(self.text))
        path.write_bytes(b"CMA3" + struct.pack("<II", len(TABLES), rate) + head + body + bytes(self.text))


class Converter:
    def __init__(self, b, rate):
        self.rate = rate
        self.b, self.n, self.w = b, b.nodes, Writer()
        self.holder, self.notes = {}, collections.Counter()
        for kind in ("group", "master", "input", "return"):
            for bus in b.by_kind[kind]:
                for x in bus.pre + bus.post:
                    self.holder[x] = bus.id
        self.sounds, self.loops = {}, set()

    def order(self, buses):
        """Buses sorted so that sound always flows to later ones. Returns {id: position}.

        A bus may send to a return that plays into the same bus: that sound arrives one step (8 ms) later."""
        inside, done, busy = set(buses), [], set()

        def feeds(i, target):
            while i in inside and i != target:
                i = self.n[i].output
            return i == target

        def visit(i):
            if i in done or i not in inside:
                return
            if i in busy:
                sys.exit("the mixer has a loop")
            busy.add(i)
            bus = self.n[i]
            visit(bus.output)
            for x in bus.pre + bus.post:
                fx = self.n[x]
                if fx.kind == "send":
                    if not feeds(fx.to, i):
                        visit(fx.to)
                elif fx.kind == "sidechain":
                    for t in fx.targets:
                        if self.holder.get(t) != i:
                            visit(self.holder.get(t))
            busy.discard(i)
            done.append(i)

        for i in buses:
            visit(i)
        return {i: len(done) - 1 - k for k, i in enumerate(done)}

    def curve(self, c, time):
        """Curves over a parameter hold decimal numbers; curves over time hold whole ones in the same place."""
        x = (lambda v: float(struct.unpack("<I", struct.pack("<f", v))[0])) if time else (lambda v: v)
        points = [(x(p[0]), p[1], p[2], p[3]) for p in self.b.curves[c].points]
        return self.w.many("curve", [self.w.many("point", points, True)], True)[0]

    def properties(self, node, sources):
        rows = []
        for p in node.props:
            if p.method not in METHODS_USED:
                sys.exit(f"unknown way to combine automation: {p.method}")
            mapping = self.w.many("mapping", [self.w.many("point", [(x, y, 0.0, 0) for x, y in self.n[p.mapping].points], True)], True)[0]
            controls = []
            for c in p.controllers:
                source = sources.get(c, -2)  # not listed anywhere: an instrument's own fade, over the event's timeline if it is on it
                if source == -2 and self.n[c].owner != node.id or source == -2 and node.kind not in ("wave", "multi", "scatter", "event_instrument"):
                    self.notes["automation without a source"] += 1
                else:
                    controls.append((source, self.curve(self.n[c].curve, source < 0)))
            mods = []
            for m in p.modulators:
                m = self.n[m]
                if m.type == "adsr":
                    mods.append((0, *m.values))
                elif m.type == "random":
                    mods.append((1, m.values[0], *[0.0] * 9))
                else:
                    self.notes[f"modulator {m.type}"] += 1
            if controls or mods:
                rows.append((p.index & 0x7fffffff, p.method, mapping, *self.w.many("control", controls, True), *self.w.many("modulator", mods, True)))
        return self.w.many("property", rows)

    def buses(self, ids, sources, effect_row, bus_ref, vca):
        """Add buses and their effects. Every effect gets a row number before anything refers to it."""
        order = self.order(ids)
        rows, effects = [], []
        for i in ids:
            for x in self.n[i].pre + self.n[i].post:
                effect_row[x] = len(self.w.rows["effect"]) + len(effects)
                effects.append(x)
        for x in effects:
            fx, target, level, side = self.n[x], 0, 0.0, (0, 0)
            kind, values = 0, []
            if fx.kind == "send":
                kind, target, level = SEND, bus_ref(fx.to), fx.level
            elif fx.kind == "sidechain":
                kind = SIDECHAIN if fx.active else 0
                side = self.w.many("number", [(float(effect_row[t]),) for t in fx.targets if t in effect_row])
                if len(fx.targets) != side[1]:
                    self.notes["sidechain to another event"] += 1
            else:
                kind = EFFECTS.get(fx.dsp, 0)
                if not kind:
                    self.notes[f"effect type {fx.dsp} left out"] += 1
                values = [(struct.unpack("<I", v)[0] if len(v) == 4 else 0) if isinstance(v, bytes) else v for v in fx.values]
            if getattr(fx, "bypass", False):
                kind = 0
            self.w.add("effect", kind, *self.w.many("number", [(float(v),) for v in values], True), *self.properties(fx, sources), target, level, *side)
        for i in ids:
            bus = self.n[i]
            pre = [effect_row[x] for x in bus.pre]
            post = [effect_row[x] for x in bus.post]
            first = pre[0] if pre else post[0] if post else 0
            rows.append((self.w.name(self.b.names.get(i, "")), bus_ref(bus.output), bus.volume, bus.pitch, first, len(pre), first + len(pre), len(post),
                         *self.properties(bus, sources), order[i], vca.get(i, 0)))
        return self.w.many("bus", rows)

    def globals(self):
        names = {i: self.b.names[i] for i in self.b.names if i in self.n and self.b.names[i].startswith("bus:")}
        ids = set(names)
        for e in self.b.by_kind["event"]:
            i = self.n[e.input].output if e.input in self.n else NONE  # snapshots have no sound of their own
            while i in self.n:
                ids.add(i)
                i = self.n[i].output
        ids = sorted(ids, key=lambda i: (names.get(i, "~"), i))
        self.global_bus = {i: k for k, i in enumerate(ids)}
        vca = collections.Counter()
        for k, v in enumerate(self.b.by_kind["vca"]):
            self.w.add("vca", self.w.name(self.b.names[v.id]), v.volume)
            for s in v.strips:
                vca[s] |= 1 << k
        self.global_effect = {}
        self.buses(ids, {}, self.global_effect, lambda i: self.global_bus.get(i, -1), vca)
        self.snapshot_row = {}
        for s in {x.id: x for x in self.b.by_kind["snapshot"]}.values():
            changes = []
            for target, index, value in s.entries:
                if target in self.global_bus:
                    changes.append((0, self.global_bus[target], index, value))
                elif target in self.global_effect:
                    changes.append((1, self.global_effect[target], index, value))
                else:
                    self.notes["snapshot change without a target"] += 1
            self.snapshot_row[s.id] = self.w.add("snapshot", s.priority, s.intensity, *self.properties(s, {}), *self.w.many("change", changes))

    def sound(self, i, loops):
        s = self.n[i]
        key = (s.bank, s.index)
        self.sounds.setdefault(key, len(self.sounds))
        if loops:
            self.loops.add(key)
        return self.sounds[key]

    def instrument(self, i):
        if i in self.done:
            return self.done[i]
        x, w = self.n[i], self.w
        entries = stubs = (0, 0)
        kind, what, mode, most, low, high, intensity = 0, 0, 0, 1, 0.0, 0.0, 100.0
        if x.kind == "wave":
            what = self.sound(x.sound, x.loops)
        elif x.kind in ("multi", "scatter"):
            kind = 1 if x.kind == "multi" else 2
            entries = w.many("entry", [(self.instrument(e), weight) for e, weight in x.entries])
            mode = 3 if x.global_order else x.mode
            if kind == 2:
                most, low, high = x.max_spawn, x.low, x.high
        elif x.kind == "event_instrument":
            kind, intensity = 3, x.intensity
            what = self.event_row.get(x.event, -1)
            if what < 0:
                self.notes["nested event missing"] += 1
            else:
                slots = {l: k for k, l in enumerate(self.slots[x.event])}
                # The same parameter in both events is one: the nested event follows. Others can be automated, as property 2000 + parameter.
                stubs = w.many("stub", [(slots[p], v, self.slot.get(p, -1)) for _, p, v in x.stubs if p in slots])
                linked = {k: 2000 + slots[p] for k, p, _ in x.stubs if p in slots}
                for p in x.props:
                    p.index = linked.get(p.index, p.index)
        else:
            self.notes[f"instrument {x.kind} left out"] += 1
            kind = 4
        out = self.bus_ref(x.o_output)
        self.done[i] = w.add("instrument", kind, what, x.volume, x.pitch, x.loops, x.flags, x.chance, *x.delay, x.seek_percent, intensity,
                             x.trim * self.rate // 48000, out, *self.properties(x, self.sources), *entries, mode, min(most, 64), low, high, *stubs)
        return self.done[i]

    def endless(self, i):
        """Can this event go on until it is stopped? The game keeps moving the sound source only for those."""
        e, n = self.n[i], self.n

        def loops(k):
            x = n[k]
            return (x.kind == "scatter" or x.loops < 0 or x.kind == "event_instrument" and x.event in n and x.event != i and self.endless(x.event)
                    or any(loops(y) for y, _ in getattr(x, "entries", [])))

        t = n[e.timeline]
        boxes = [b[0] for l in e.layouts for b in n[l].boxes]  # the timeline stops what is on it when it passes the end
        return e.snapshot != NONE or any(j.follow for j in self.jumps.get(i, [])) or bool(t.sustain) or any(map(loops, boxes))

    def event(self, e):
        w, n = self.w, self.n
        t = n[e.timeline]
        layouts = [n[l] for l in e.layouts]
        self.sources = {c: -1 for c in t.controllers}
        for k, l in enumerate(layouts):
            self.sources.update({c: k for c in l.controllers})
        # the event's own buses: input, master, then every track its instruments play into, and the returns those send to
        local = [i for i in (e.input, e.master) if i in n]

        def reach(i):
            while i in n and i not in local and i not in self.global_bus:
                local.append(i)
                for x in n[i].pre + n[i].post:
                    if n[x].kind == "send":
                        reach(n[x].to)
                i = n[i].output

        def tracks(i):
            x = n[i]
            reach(x.o_output)
            for y, _ in getattr(x, "entries", []):
                tracks(y)

        for x in n[e.master].pre + n[e.master].post:
            if n[x].kind == "send":
                reach(n[x].to)
        for b in t.boxes + t.locked:
            tracks(b[0])
        for l in layouts:
            for b in l.boxes:
                tracks(b[0])
        place = {i: k for k, i in enumerate(local)}

        def bus_ref(i):  # own buses are -2, -3, ...; shared ones count from 0; -1 is nothing
            return -2 - place[i] if i in place else self.global_bus.get(i, -1)

        n[e.master].output = e.input
        self.bus_ref = bus_ref
        first_effect = len(w.rows["effect"])
        rows = {}
        buses = self.buses(local, self.sources, rows, bus_ref, {})
        effects = (first_effect, len(w.rows["effect"]) - first_effect)
        self.done = {}
        self.slot = {l.parameter: k for k, l in enumerate(layouts)}
        boxes = [[(self.instrument(i), start, length) for i, start, length in sorted(x, key=lambda b: b[1])] for x in (t.boxes, t.locked)]
        zones = w.many("zone", [(self.instrument(i), k, start, length) for k, l in enumerate(layouts) for i, start, length in l.boxes])
        slot = {l.parameter: k for k, l in enumerate(layouts)}
        markers = {m[0]: m[1] if m[1] < 1 << 31 else 0 for m in t.markers}  # one lies just before the start
        jumps = []
        for j in self.jumps.get(e.id, []):
            conditions = []
            for p, low, high in j.conditions:
                if p in slot:
                    conditions.append((slot[p], low, high))
                else:
                    self.notes["condition on a missing parameter"] += 1
            jumps.append((j.start, max(j.end, j.start), markers[j.to], *w.many("condition", conditions), *j.quantization, j.chance, j.flags, int(j.follow),
                          getattr(j, "length", 0), getattr(j, "lead_in", 0), getattr(j, "lead_out", 0)))
        jumps.sort(key=lambda j: (j[7 + 1], j[0]))
        parameters = [(w.name(n[l.parameter].name), *(getattr(n[l.parameter], k) for k in ("minimum", "maximum", "default", "seek_up")),
                       n[l.parameter].seek_down if n[l.parameter].automatic else n[l.parameter].seek_up, 0.0, n[l.parameter].type,
                       *self.properties(n[l.parameter], self.sources)) for l in layouts]
        spatial = any(n[x].kind == "effect" and n[x].dsp == 27 and n[x].values[0] == 2 for i in local for x in n[i].pre + n[i].post)
        flags = spatial | (not self.endless(e.id)) << 1 | (e.snapshot != NONE) << 2
        end = max([s + l for _, s, l in t.boxes + t.locked] + [0])
        w.rows["event"][self.event_row[e.id]] = (
            w.name(self.b.names.get(e.id, "")), flags, self.snapshot_row.get(e.snapshot, -1), e.polyphony, e.steal, *buses, *effects,
            *w.many("parameter", parameters), *w.many("box", boxes[0]), *w.many("box", boxes[1]), *zones, *w.many("jump", jumps),
            *w.many("sustain", [(s,) for s in t.sustain]), *w.many("tempo", [(p, a, c, bpm) for _, a, c, p, bpm in sorted(t.tempo, key=lambda x: x[3])]),
            end)

    def run(self):
        events = list({e.id: e for e in self.b.by_kind["event"]}.values())
        self.event_row = {e.id: k for k, e in enumerate(events)}
        self.slots = {e.id: [self.n[l].parameter for l in e.layouts] for e in events}
        marker_of = {m[0]: e.id for e in events for m in self.n[e.timeline].markers}
        self.jumps = collections.defaultdict(list)
        for j in {x.id: x for x in self.b.by_kind["transition"]}.values():
            if j.to in marker_of:
                self.jumps[marker_of[j.to]].append(j)
            else:
                self.notes["jump without a destination"] += 1
        self.globals()
        self.w.rows["event"] = [None] * len(events)
        if max(map(len, self.slots.values())) > 24:
            sys.exit("an event has too many parameters")
        for e in events:
            self.event(e)
        return self.w


def convert_sounds(b, c, out, mix, tool, vgmstream):
    """Decode every sound that an event uses and store it as ADPCM. Sounds start on a 256-byte block."""
    keys = sorted(c.sounds, key=c.sounds.get)
    jobs = os.cpu_count() or 2

    def convert(key):
        path = b.sounds[key[0]][0]
        play = subprocess.Popen([vgmstream, "-i", "-p", "-s", str(key[1] + 1), str(path)], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        r = subprocess.run([tool, str(c.rate), mix] + ["loop"] * (key in c.loops), stdin=play.stdout, capture_output=True)
        play.stdout.close()
        problem = play.stderr.read().decode(errors="replace")
        if play.wait() or r.returncode:
            raise RuntimeError(f"cannot convert sound {key[1]} of {path.name}: {problem} {r.stderr.decode(errors='replace')}")
        return r.stdout, *map(int, r.stderr.split())

    done, at = 0, 0
    with open(out / "sounds.bin", "wb") as f, concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        for i in range(0, len(keys), 64):  # in small groups, so that finished sounds do not pile up in memory
            for key, (data, *shape) in zip(keys[i:i + 64], pool.map(convert, keys[i:i + 64])):
                f.write(data)
                c.w.rows["sound"].append((at // 256, *shape))
                at += len(data)
                done += 1
                if done % 500 == 0:
                    print(f"      {done} of {len(keys)} sounds", flush=True)
    return at


def main(folder, out, rate, mix, tool=None, vgmstream=None):
    if rate not in ("32000", "24000") or mix not in ("stereo", "mono"):
        sys.exit(__doc__)
    out = pathlib.Path(out)
    out.mkdir(parents=True, exist_ok=True)
    b = banks.load(folder)
    c = Converter(b, int(rate))
    w = c.run()
    size = 0
    if tool:
        size = convert_sounds(b, c, out, mix, str(pathlib.Path(tool).resolve()), str(pathlib.Path(vgmstream).resolve()))
    w.save(out / "events.bin", c.rate)
    print(f"{len(w.rows['event'])} events, {len(c.sounds)} sounds, {size / 2**20:.0f} MB; event file {(out / 'events.bin').stat().st_size / 1024:.0f} KB")
    if c.notes:
        print("simplified: " + ", ".join(f"{k} ({v})" for k, v in c.notes.items()))
    if "-v" in sys.argv:
        print({k: len(v) for k, v in w.rows.items()})


if __name__ == "__main__":
    a = [x for x in sys.argv[1:] if x != "-v"]
    if len(a) not in (4, 6):
        sys.exit(__doc__)
    main(*a)
