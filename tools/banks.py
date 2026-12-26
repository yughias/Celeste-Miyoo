"""Read FMOD Studio banks (file version 0x67, as shipped with the game) into plain Python objects.

Usage: banks.py BANK_DIR        prints a summary
The layout follows the FModBankParser project (https://github.com/Masusder/FModBankParser, Apache License 2.0).
Every block must be read to its last byte, or reading stops with an error.
"""
import collections
import pathlib
import struct
import sys

VERSION = 0x67
NONE = bytes(16)
# blocks that start a new object, and the ones that add to it
STARTS = {"IBSB": "input", "GBSB": "group", "RBSB": "return", "MBSB": "master", "BEFB": "effect", "PEFB": "plugin", "SEFB": "send",
          "SCEF": "sidechain", "MUIB": "multi", "SPIB": "scatter", "PRIB": "programmer", "EVIB": "event_instrument",
          "WAIB": "wave", "TRNB": "transition", "EVTB": "event", "MODB": "modulator", "PRMB": "parameter", "PMLB": "layout", "WAV ": "sound",
          "TLNB": "timeline", "SNAB": "snapshot", "VCAB": "vca", "CURV": "curve", "CTRL": "controller", "MAP ": "mapping"}


class Node:
    def __init__(self, kind, **fields):
        self.kind, self.props, self.controllers = kind, [], []
        self.__dict__.update(fields)

    def __repr__(self):
        return f"{self.kind}({', '.join(f'{k}={v.hex()[:6] if isinstance(v, bytes) else v}' for k, v in self.__dict__.items() if k != 'kind')})"


class Reader:
    def __init__(self, data, pos, end):
        self.data, self.pos, self.end = data, pos, end

    def take(self, fmt):
        v = struct.unpack_from("<" + fmt, self.data, self.pos)
        self.pos += struct.calcsize("<" + fmt)
        if self.pos > self.end:
            raise ValueError("read past the end of a block")
        return v if len(v) != 1 else v[0]

    def id(self):
        return self.take("16s")

    def count(self):
        n = self.take("H")
        return (n & 0x7fff) | self.take("H") << 15 if n & 0x8000 else n

    def text(self):
        return self.take(f"{self.count()}s").decode("utf-8")

    def list(self, read, sized=False):
        """Lists store one item size, or one per item when items vary (sized)."""
        n = self.count() >> 1
        if n and not sized:
            self.take("H")
        out = []
        for _ in range(n):
            if sized:
                self.take("H")
            out.append(read())
        return out

    def ids(self):
        return self.list(self.id)

    def routable(self):
        self.take("H")
        return dict(output=self.id(), channels=self.take("I"), mask=self.take("I"))

    def strip(self):
        self.take("H")
        volume, pitch = self.take("ff")
        return dict(volume=volume, pitch=pitch)

    def quantization(self):
        return self.take("Ii")  # unit (0 none, 1 bar, 2 eighth note), multiplier

    def box(self):
        return self.id(), *self.take("II")

    def pair(self):
        return self.id(), self.id()


def bus(r):
    d = dict(flags=r.take("B"), layout=r.take("I"), pre=r.ids(), post=r.ids(), **r.strip())
    d["polyphony"], d["steal"] = r.take("ii")
    d["pre_layouts"], d["post_layouts"] = r.list(lambda: r.take("I")), r.list(lambda: r.take("I"))
    return d


def instrument(r):
    d = dict(timeline=r.id())
    d["volume"], d["pitch"], d["loops"], d["flags"], d["offset3d"], d["chance"] = r.take("ffiBff")
    d["delay"], d["quantization"], d["control"] = r.take("ff"), r.quantization(), r.id()
    d["pitch_reference"], d["seek"], d["polyphony"] = r.take("ffi")
    d["output"] = r.routable()["output"]
    d["steal"], d["trim"], d["seek_percent"], d["pitch_minimum"] = r.take("iIff")
    return d


def event(r):
    d = dict(id=r.id(), snapshot=r.id(), timeline=r.id(), input=r.id(), master=r.id())
    d["polyphony"], d["priority"], d["steal"], d["scheduling"] = r.take("iiBi")
    d["layouts"] = r.ids()
    d["floats"] = r.list(lambda: (r.text(), r.take("f")), True)
    d["strings"] = r.list(lambda: (r.text(), r.text()), True)
    d["doppler"], d["steal"], d["cooldown"], d["flags"] = r.take("fifI")
    return d


def timeline(r):
    d = dict(id=r.id(), legacy=r.id(), boxes=r.list(r.box), locked=r.list(r.box), sustain=r.list(lambda: r.take("I")))
    d["markers"] = r.list(lambda: (r.id(), r.take("I"), r.text()), True)
    d["tempo"] = r.list(lambda: (r.id(), *r.take("iiIf")))  # signature, position, beats per minute
    return d


def transition(r):
    d = dict(id=r.id(), to=r.id())
    d["start"], d["end"] = r.take("II")
    d["conditions"] = r.list(lambda: (r.id(), *r.take("ff")))
    d["quantization"], d["chance"], d["flags"], d["relative"], d["follow"] = r.quantization(), *r.take("fI??")
    return d


def transition_timeline(r):
    d = dict(length=r.take("I"), fade_overrides=r.list(r.pair), t_locked=r.list(r.box), t_boxes=r.list(r.box))
    d["lead_in"], d["lead_out"] = r.take("II")
    d["fade_in"], d["fade_out"], d["fade_mapping"] = r.list(r.pair), r.list(r.pair), r.id()
    return d


def parameter(r):
    d = dict(id=r.id(), hidden=r.take("?"), type=r.take("I"), name=r.text())
    d["minimum"], d["maximum"], d["default"], d["velocity"], d["seek_up"] = r.take("fffff")
    r.take("?")
    d["seek_down"], d["automatic"] = r.take("f?")
    return d


def modulator(r):
    r.take("H")
    d = dict(id=r.id(), owner=r.id())
    d["property"], t, d["property_type"] = r.take("iii")
    d["type"] = ("adsr", "random", "envelope", "lfo")[t]
    d["values"] = {"adsr": lambda: r.take("10f"), "random": lambda: (r.take("f"),), "envelope": lambda: r.take("5f"),
                   "lfo": lambda: r.take("IIffff")}[d["type"]]()
    return d


def effect_values(r):
    out = []
    for _ in range(r.take("i")):
        t = r.take("i")
        out.append(r.take("i") if t == 1 else r.take("f") if t == 0 else r.take("?") if t == 2 else r.take(f"{r.count()}s"))
    return dict(values=out)


READ = {
    "IBSB": lambda r: dict(id=r.id(), **r.routable()), "GBSB": lambda r: dict(id=r.id(), **r.routable()),
    "RBSB": lambda r: dict(id=r.id(), **r.routable()), "MBSB": lambda r: dict(id=r.id(), **r.routable()), "BUS ": bus,
    "BEFB": lambda r: dict(id=r.id(), dsp=r.take("I"), bypass=r.take("?")),
    "PEFB": lambda r: dict(id=r.id(), plugin=r.text(), name=r.text(), bypass=r.take("?")),
    "SEFB": lambda r: dict(id=r.id(), to=r.id(), level=r.take("f"), bypass=r.take("?")),
    "SCEF": lambda r: dict(id=r.id(), active=r.take("?"), targets=r.ids(), modulators=r.ids()),
    "PMEF": effect_values, "EFFB": lambda r: dict(zip(("e_flags", "mix", "wet", "dry", "gain"), r.take("Iffff"))),
    "MUIB": lambda r: dict(id=r.id()),
    "SPIB": lambda r: dict(id=r.id(), **dict(zip(("max_spawn", "spawns", "low", "high", "delay_low", "delay_high", "spawn_steal", "rate"), r.take("iiffffif")))),
    "PLST": lambda r: dict(mode=r.take("i"), selection=r.take("i"), entries=r.list(lambda: (r.id(), r.take("f"))), global_order=r.take("?")),
    "PRIB": lambda r: dict(id=r.id(), name=r.text()),
    "EVIB": lambda r: dict(id=r.id(), event=r.id(), intensity=r.take("f"), stubs=r.list(lambda: (r.take("I"), r.id(), r.take("f")))),
    "WAIB": lambda r: dict(id=r.id(), sound=r.id()), "INST": instrument,
    "TRNB": transition, "TRTL": transition_timeline, "EVTB": event, "TLNB": timeline, "PRMB": parameter, "MODB": modulator,
    "PMLB": lambda r: dict(id=r.id(), parameter=r.id(), legacy=r.id(), boxes=r.list(lambda: (r.id(), *r.take("ff")))),
    "WAV ": lambda r: dict(id=r.id(), size=r.take("H"), bank=r.take("i"), index=r.take("i"), loading=r.take("I")),
    "SNAB": lambda r: dict(id=r.id(), priority=r.take("i"), entries=r.list(lambda: r.take("I16sIf")[1:]), blending=r.take("?"),
                           method=r.take("I"), intensity=r.take("f")),
    "VCAB": lambda r: dict(id=r.id(), strips=r.ids(), **r.strip()),
    "CURV": lambda r: dict(id=r.id(), owner=r.id(), points=r.list(lambda: r.take("fffI"))),
    "CTRL": lambda r: dict(id=r.id(), owner=r.id(), curve=r.id(), property=r.take("i")),
    "MAP ": lambda r: dict(id=r.id(), points=r.list(lambda: r.take("ff"))),
}


class Banks:
    def __init__(self):
        self.nodes, self.curves, self.names, self.by_kind = {}, {}, {}, collections.defaultdict(list)
        self.sounds = []  # (bank path, FSB5 offset, size), in reading order

    def load(self, path):
        data = memoryview(path.read_bytes())
        if bytes(data[:4]) != b"RIFF" or bytes(data[8:12]) != b"FEV ":
            sys.exit(f"{path.name}: not an FMOD Studio bank")
        self.path, self.fsb, self.sound_blocks = path, len(self.sounds), []
        self.walk(data, 12, 8 + struct.unpack_from("<I", data, 4)[0], None)
        self.sounds += [(path, *b) for b in self.sound_blocks]

    def walk(self, data, pos, end, owner):
        """Blocks inside one list describe one object. Parts of it can be in a list of their own."""
        while pos + 8 <= end:
            tag, size = struct.unpack_from("<4sI", data, pos)
            tag, start = tag.decode("latin-1"), pos + 8
            pos = start + size + (size & 1)
            if start + size > len(data):
                raise ValueError(f"{self.path.name}: block {tag!r} is cut off")
            if not size:
                continue
            r = Reader(data, start, start + size)
            if tag == "LIST":
                r.take("4s")
                owner = self.walk(data, start + 4, start + size, owner)
                continue
            if tag == "FMT ":
                if r.take("II")[0] != VERSION:
                    sys.exit(f"{self.path.name}: this bank version is not supported; use the current game version")
            elif tag == "SNDH":
                self.sound_blocks = r.list(lambda: r.take("II"))
            elif tag == "STDT":
                self.strings(r)
            elif tag == "CTRO":
                owner.controllers += r.ids()
            elif tag == "PROP":
                p = Node("property", index=r.take("I"), method=r.take("H"), type=r.take("H"), mapping=r.id())
                p.controllers, p.modulators = r.ids(), r.ids()
                owner.props.append(p)
            elif tag in READ:
                try:
                    d = READ[tag](r)
                except (struct.error, IndexError, UnicodeDecodeError) as e:
                    raise ValueError(f"{self.path.name}: cannot read {tag!r} at {start}: {e}")
                if tag in STARTS:
                    owner = Node(STARTS[tag], **d)
                    owner.source = self.path.stem
                    if tag == "WAV ":
                        owner.bank += self.fsb
                    where = self.curves if owner.kind == "curve" else self.nodes  # some curves share their controller's id
                    if owner.id in where and where[owner.id].kind != owner.kind:
                        raise ValueError(f"{self.path.name}: an id is used twice")
                    where[owner.id] = owner
                    self.by_kind[owner.kind].append(owner)
                else:
                    owner.__dict__.update({("o_" + k if k in ("output", "id") else k): v for k, v in d.items()})
            elif tag in ("LCNT", "BNKI", "HASH", "STBL", "SND ", "DEL ", "MUTE", "REFI", "LANG"):
                continue
            else:
                self.unknown = getattr(self, "unknown", collections.Counter())
                self.unknown[tag] += 1
                continue
            if tag not in ("STDT",) and r.pos != start + size and not (tag == "FMT "):
                raise ValueError(f"{self.path.name}: {tag!r} at {start} has {start + size - r.pos} bytes left")
        return owner

    def strings(self, r):
        """Names are a tree of shared pieces; each id points to its last piece."""
        if r.take("I") != 1:
            raise ValueError("unknown name table")
        pieces, ids = r.list(lambda: r.take("II")), r.ids()
        text = bytes(r.take(f"{r.count()}s"))
        small = lambda: [int.from_bytes(r.take("3s"), "little") for _ in range(r.count())]
        leaves, parents = small(), small()
        for i, node in zip(ids, leaves):
            parts = []
            while node != 0xffffff:
                at = pieces[node][0] & 0xffffff
                if at != 0xffffff:
                    parts.append(text[at:text.index(0, at)])
                node = parents[node]
            self.names[i] = b"".join(reversed(parts)).decode("utf-8")


def load(folder):
    b = Banks()
    files = sorted(pathlib.Path(folder).glob("*.bank"), key=lambda p: (not p.name.startswith("Master"), p.name))
    if not files:
        sys.exit(f"no sound banks in {folder}")
    for p in files:
        b.load(p)
    return b


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    b = load(sys.argv[1])
    print({k: len(v) for k, v in b.by_kind.items()}, "names", len(b.names), "sound blocks", [(p.name, o, n) for p, o, n in b.sounds])
    print("skipped", dict(getattr(b, "unknown", {})))
