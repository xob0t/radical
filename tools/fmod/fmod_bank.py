"""Pure-Python reader for FMOD Studio .bank files (RIFF "FEV " containers).

Supports FMOD Studio 2.01 (format version 0x87) and 2.03 (format version 0x92), including optional
in-memory XOR+bit-reverse decryption of encrypted FSB5 "SND " chunks. Adapted from xob0t/rubinite-vita
and xob0t/rubinite-radical (MIT, (c) 2026 xob0t) into Radical's shared opt-in FMOD pack library.

Pure Python standard library — no vgmstream or WAV extraction. Used by tools/fmod/fmod_rules.py to emit
events.json for Radical's zero-transcode multi-subsound FSB5 audio path.
"""

import itertools
import os
import struct
import sys
from collections import Counter
from dataclasses import dataclass, field
from pathlib import Path

TIMELINE_RATE = 48000
FORMAT_VERSION_201 = 0x87
FORMAT_VERSION_203 = 0x92
FORMAT_VERSION = FORMAT_VERSION_203
SUPPORTED_FORMAT_VERSIONS = (FORMAT_VERSION_201, FORMAT_VERSION_203)
ZERO = bytes(16)
# FSB5 sample rate codes (mode bits unless overridden by extra chunk kind 2); matches runtime/audio/fsb5.cpp.
FSB_RATES = {
    0: 4000, 1: 8000, 2: 11000, 3: 11025, 4: 16000, 5: 22050, 6: 24000, 7: 32000, 8: 44100, 9: 48000, 10: 96000,
}
FSB_CHANNELS = (1, 2, 6, 8)
# Bit-reversal lookup table for FMOD FSB5 stream encryption (involution).
_BITREV = bytes(int(f"{i:08b}"[::-1], 2) for i in range(256))
# FMOD.DSP_TYPE (FMOD 2.01 / 2.03), for built-in effects found in banks.
DSP_NAMES = {
    3: "lowpass", 5: "highpass", 6: "echo", 7: "fader", 8: "flange", 9: "distortion", 11: "limiter",
    13: "pitch shift", 14: "chorus", 18: "compressor", 19: "SFX reverb", 20: "lowpass simple", 22: "tremolo",
    26: "highpass simple", 27: "panner", 28: "three-band EQ", 29: "FFT", 30: "loudness meter",
    35: "object panner", 36: "multiband EQ",
}
DSP_DISTORTION, DSP_LIMITER, DSP_COMPRESSOR, DSP_PAN, DSP_OBJECTPAN = 9, 11, 18, 27, 35
PROP_VOLUME, PROP_PITCH, PROP_PARAMETER, PROP_INTENSITY, PROP_FADE, PROP_START_OFFSET = 0, 1, 2, 3, 4, 11
PROP_EFFECT = 1000
PROP_NAMES = {PROP_VOLUME: "volume (a send: level)", PROP_PITCH: "pitch"}
VOLUME_MAP = [
    (-42.0, -80.0), (-39.0, -60.0), (-36.0, -50.0), (-32.0, -40.0), (-27.0, -30.0), (-20.0, -20.0),
    (-10.0, -10.0), (0.0, 0.0), (10.0, 10.0),
]
PITCH_MAP = [(-1.0, -24.0), (1.0, 24.0)]
SILENCE_DB = -80.0
PARAM_GLOBAL, PARAM_DISCRETE, PARAM_BUILTIN, PARAM_LABELED = 0x1, 0x8, 0x10, 0x20
OP_PARAMETER, OP_JOIN, OP_STOPPING, OP_AND = 0x11, 0x02, 0x03, 0x30
COND_INVERT = 0x100
COND_EXCLUSIVE_MAXIMUM = 0x200
MOD_AHDSR, MOD_RANDOM = 0, 1
READ_LISTS = {
    b"IBSS", b"GBSS", b"RBSS", b"MBSS", b"BEFX", b"SEFX", b"SCFX", b"PEFX", b"VCAS", b"EVTS", b"TLNS", b"PMLS",
    b"PRMS", b"CTRS", b"CRVS", b"MPGS", b"MUIS", b"SPIS", b"EVIS", b"WAIS", b"CMDS", b"WAVS", b"SNAS",
    b"MODS",
}
EMPTY_LISTS = {b"PRTS", b"SSFX", b"PRIS", b"EFIS", b"SLNS", b"LWVS"}


class Reader:
    """Little-endian fields of one chunk body, read in order."""

    def __init__(self, data: bytes, at: int = 0, end: int | None = None):
        self.data, self.at = data, at
        self.end = len(data) if end is None else end

    def take(self, fmt):
        values = struct.unpack_from("<" + fmt, self.data, self.at)
        self.at += struct.calcsize("<" + fmt)
        return values if len(values) > 1 else values[0]

    def guid(self):
        self.at += 16
        return bytes(self.data[self.at - 16 : self.at])

    def packed(self):
        """FMOD's packed unsigned integer: 15 bits, or 31 in two words when the first has its top bit."""
        low = self.take("H")
        return (low & 0x7FFF) | (self.take("H") << 15) if low & 0x8000 else low

    def string(self):
        size = self.packed()
        self.at += size
        return bytes(self.data[self.at - size : self.at]).decode("utf-8")

    def array(self, read_item):
        """Array with count<<1, low bit set when a fixed stride follows; otherwise per-item packed size."""
        raw = self.packed()
        stride = self.packed() if raw & 1 and raw >> 1 else None
        items = []
        for _ in range(raw >> 1):
            size = stride if stride is not None else self.packed()
            items.append(read_item(Reader(self.data, self.at, self.at + size)))
            self.at += size
        return items

    def rest(self):
        return bytes(self.data[self.at : self.end])


def chunks(data: bytes, start: int, end: int):
    at = start
    while at + 8 <= end:
        cid = bytes(data[at : at + 4])
        size = struct.unpack_from("<I", data, at + 4)[0]
        yield cid, at + 8, at + 8 + size
        at += 8 + size + (size & 1)


def list_body(data, start, end):
    """A LIST's chunks by id: {id: body} for single chunks, {kind: [body, ...]} for inner LISTs and PROP chunks."""
    found = {b"PROP": []}
    for cid, s, e in chunks(data, start, end):
        if cid == b"LIST":
            kind = bytes(data[s : s + 4])
            inner = list_body(data, s + 4, e)
            if kind == b"PRPS":
                found[b"PROP"] += inner[b"PROP"]
            else:
                found.setdefault(kind, []).append(inner)
        elif cid == b"PROP":
            found[b"PROP"].append(bytes(data[s:e]))
        else:
            found[cid] = bytes(data[s:e])
    return found


# ---------------------------------------------------------------- FSB5 decryption & Unity settings key loader


def _normalize_key(key: bytes | str | None) -> bytes | None:
    if key is None:
        return None
    raw = key.encode("utf-8") if isinstance(key, str) else bytes(key)
    return raw if raw else None


def decrypt_fsb5_bytes(data: bytes | memoryview, key: bytes | str) -> bytes:
    """Decrypt FMOD Studio FSB5 encrypted bytes (bit-reverse each byte, then XOR cycling key)."""
    key_bytes = _normalize_key(key)
    if not key_bytes:
        return bytes(data)
    klen = len(key_bytes)
    rev = _BITREV
    return bytes(rev[b] ^ key_bytes[i % klen] for i, b in enumerate(data))


def encrypt_fsb5_bytes(data: bytes | memoryview, key: bytes | str) -> bytes:
    """Encrypt plaintext FSB5 bytes with FMOD Studio's XOR + bit-reverse cipher (inverse of decrypt_fsb5_bytes)."""
    key_bytes = _normalize_key(key)
    if not key_bytes:
        return bytes(data)
    klen = len(key_bytes)
    rev = _BITREV
    return bytes(rev[b ^ key_bytes[i % klen]] for i, b in enumerate(data))


def _lz4_decompress_block(src: bytes | memoryview, uncompressed_size: int) -> bytes:
    """Minimal pure-Python raw LZ4/LZ4HC block decompressor (fallback when tools/recovered/unityfs.py is absent)."""
    if uncompressed_size == 0:
        return b""
    buf = memoryview(src)
    src_len = len(buf)
    out = bytearray(uncompressed_size)
    ip = 0
    op = 0
    while ip < src_len:
        token = buf[ip]
        ip += 1
        lit = token >> 4
        if lit == 15:
            while True:
                b = buf[ip]
                ip += 1
                lit += b
                if b != 255:
                    break
        out[op : op + lit] = buf[ip : ip + lit]
        ip += lit
        op += lit
        if ip >= src_len:
            break
        off = buf[ip] | (buf[ip + 1] << 8)
        ip += 2
        if off == 0 or off > op:
            raise ValueError("Corrupt LZ4 block: invalid match offset")
        match = (token & 15) + 4
        if (token & 15) == 15:
            while True:
                b = buf[ip]
                ip += 1
                match += b
                if b != 255:
                    break
        if off >= match:
            src_pos = op - off
            out[op : op + match] = out[src_pos : src_pos + match]
            op += match
        else:
            src_pos = op - off
            end_op = op + match
            while op < end_op:
                step = min(op - src_pos, end_op - op)
                out[op : op + step] = out[src_pos : src_pos + step]
                op += step
    if op != uncompressed_size:
        raise ValueError(f"UnityFS LZ4 output size mismatch: {op} != {uncompressed_size}")
    return bytes(out)


def _read_unityfs_entry_fallback(bundle_path: Path, entry_name: str) -> bytes:
    """Read a single named entry from a UnityFS data.unity3d archive without external dependencies."""
    with open(bundle_path, "rb") as f:
        f.seek(0, 2)
        file_size = f.tell()
        f.seek(0)
        head = f.read(min(512, file_size))
        if not head.startswith(b"UnityFS\0"):
            raise ValueError(f"{bundle_path}: not a UnityFS bundle")
        pos = 8
        (fmt,) = struct.unpack_from(">I", head, pos)
        pos += 4
        for _ in range(2):  # engine_version, revision
            pos = head.index(b"\0", pos) + 1
        _total, info_comp, info_uncomp, flags = struct.unpack_from(">QIII", head, pos)
        pos += 20
        if fmt >= 7:
            pos = (pos + 15) & ~15
        info_at = (file_size - info_comp) if (flags & 0x80) else pos
        f.seek(info_at)
        packed_info = f.read(info_comp)
        method = flags & 0x3F
        if method == 0:
            info = packed_info
        elif method in (2, 3):
            info = _lz4_decompress_block(packed_info, info_uncomp)
        else:
            raise ValueError(f"Unsupported UnityFS header compression {method}")
        data_at = pos if (flags & 0x80) else (info_at + info_comp)
        if flags & 0x200:
            data_at = (data_at + 15) & ~15

        ip = 16
        (nblocks,) = struct.unpack_from(">i", info, ip)
        ip += 4
        blocks = []
        file_off = data_at
        stream_off = 0
        for _ in range(nblocks):
            uncomp, comp, bflags = struct.unpack_from(">IIH", info, ip)
            ip += 10
            blocks.append((stream_off, stream_off + uncomp, file_off, comp, uncomp, bflags & 0x3F))
            file_off += comp
            stream_off += uncomp

        (nentries,) = struct.unpack_from(">i", info, ip)
        ip += 4
        want = entry_name.replace("\\", "/").lstrip("/").lower()
        target = None
        for _ in range(nentries):
            eoff, esize, _eflags = struct.unpack_from(">QQI", info, ip)
            ip += 20
            end_str = info.index(b"\0", ip)
            epath = info[ip:end_str].decode("utf-8", "replace")
            ip = end_str + 1
            norm = epath.replace("\\", "/").lstrip("/").lower()
            if norm == want or norm.rsplit("/", 1)[-1] == want:
                target = (eoff, esize)
                break
        if target is None:
            raise ValueError(f"{entry_name} not found in {bundle_path}")

        start_off, length = target
        end_off = start_off + length
        parts = []
        for s0, s1, foff, comp, uncomp, bmethod in blocks:
            if s1 <= start_off or s0 >= end_off:
                continue
            f.seek(foff)
            raw_blk = f.read(comp)
            dec = raw_blk if bmethod == 0 else _lz4_decompress_block(raw_blk, uncomp)
            lo = max(0, start_off - s0)
            hi = min(uncomp, end_off - s0)
            parts.append(dec[lo:hi])
        return b"".join(parts)


def _read_resources_assets(unity_data_dir: Path) -> bytes:
    """Read resources.assets bytes from a Unity *_Data directory (data.unity3d bundle or loose file)."""
    data_dir = Path(unity_data_dir)
    bundle = data_dir / "data.unity3d"
    if bundle.is_file():
        recovered_dir = Path(__file__).resolve().parents[1] / "recovered"
        if (recovered_dir / "unityfs.py").is_file():
            if str(recovered_dir) not in sys.path:
                sys.path.insert(0, str(recovered_dir))
            import unityfs  # noqa: E402

            with unityfs.UnityFS(bundle) as fs:
                entry = fs.find_entry("resources.assets")
                if entry is None:
                    raise ValueError(f"resources.assets not found in {bundle}")
                return fs.read_entry(entry)
        return _read_unityfs_entry_fallback(bundle, "resources.assets")
    loose = data_dir / "resources.assets"
    if loose.is_file():
        return loose.read_bytes()
    raise FileNotFoundError(f"Neither data.unity3d nor resources.assets found in {data_dir}")


def read_fsb5_key_from_unity_data(unity_data_dir: Path) -> bytes:
    """Extract FMODStudioSettings.EncryptionKey from Unity resources.assets in-memory (never prints or logs it)."""
    raw = _read_resources_assets(unity_data_dir)
    marker = b"FMODStudioSettings"
    needle = struct.pack("<I", len(marker)) + marker
    pos = raw.find(needle)
    if pos < 0:
        raise ValueError("FMODStudioSettings asset not found in resources.assets")
    off = pos + 4 + ((len(marker) + 3) & ~3)

    def read_aligned_str(at: int):
        if at + 4 > len(raw):
            raise ValueError("Truncated FMODStudioSettings asset")
        n = struct.unpack_from("<I", raw, at)[0]
        at += 4
        if n > 4096 or at + n > len(raw):
            raise ValueError("Invalid string length in FMODStudioSettings asset")
        val = raw[at : at + n]
        at += (n + 3) & ~3
        return val, at

    # FMODUnity.Settings (FMOD 2.01+) serialized field layout after m_Name:
    #   bool HasSourceProject (4B aligned), bool HasPlatforms (4B aligned),
    #   string sourceProjectPath, string sourceBankPath, string SourceBankPathUnformatted,
    #   int BankRefreshCooldown, bool ShowBankRefreshWindow (4B), bool AutomaticEventLoading (4B),
    #   int BankLoadType, bool AutomaticSampleLoading (4B), string EncryptionKey
    if off + 8 > len(raw):
        raise ValueError("Truncated FMODStudioSettings header")
    off += 8  # HasSourceProject, HasPlatforms
    for _ in range(3):
        _, off = read_aligned_str(off)
    if off + 20 > len(raw):
        raise ValueError("Truncated FMODStudioSettings body")
    off += 20  # BankRefreshCooldown, ShowBankRefreshWindow, AutomaticEventLoading, BankLoadType, AutomaticSampleLoading
    enc_key, _ = read_aligned_str(off)
    return bytes(enc_key)


def resolve_fsb5_key(
    fsb5_key: bytes | str | None = None,
    fsb5_key_env: str | None = None,
    unity_data_dir: Path | None = None,
) -> bytes | None:
    """Resolve an optional FSB5 decryption key in-memory without ever printing or logging it."""
    key = _normalize_key(fsb5_key)
    if key is not None:
        return key
    if fsb5_key_env:
        env_val = os.environ.get(fsb5_key_env)
        if not env_val:
            raise ValueError(f"FSB5 key environment variable {fsb5_key_env!r} is not set")
        return _normalize_key(env_val)
    if unity_data_dir is not None:
        return _normalize_key(read_fsb5_key_from_unity_data(Path(unity_data_dir)))
    return None


# ---------------------------------------------------------------- objects


@dataclass
class Subsound:
    """A waveform of the bank's FSB5."""

    index: int
    name: str
    rate: int
    channels: int
    samples: int
    vorbis_crc: int = 0


@dataclass
class Waveform:
    guid: bytes
    bank: str
    subsound: int
    mode: int  # 2 streams; 0 and 1 load into memory
    raw: int

    @property
    def stream(self):
        return self.mode == 2


@dataclass
class Condition:
    ops: list
    format_version: int = FORMAT_VERSION

    def effective_ops(self):
        for op in self.ops:
            # In Studio 2.01.09, 0x5320 passes alone and leaves either AND
            # partner in control. Preserve the raw word for inspection. This
            # was measured on 0x87 only, so keep 0x92's existing range handling.
            if self.format_version == FORMAT_VERSION_201 and op[0] == "parameter" and op[2] == 0x5320:
                continue
            yield op

    def parameters(self):
        if any(op[0] in ("stopping", "unknown") for op in self.ops):
            return None
        return [(op[1], op[3], op[4], bool(op[2] & COND_INVERT)) for op in self.effective_ops() if op[0] == "parameter"]


@dataclass
class Prop:
    index: int
    kind: int
    fader: bool
    map: bytes
    controllers: list
    modulators: list


@dataclass
class Instrument:
    guid: bytes
    kind: str  # single, multi, scatterer, event, command
    owner: bytes
    volume: float
    pitch: float
    loop_count: int
    probability: float
    delay: tuple
    max_voices: int
    bus: bytes
    channels: int
    trim: int
    start_offset: float
    trigger: Condition
    raw: dict
    waveform: bytes = ZERO
    playlist: list = field(default_factory=list)
    playlist_mode: int = 0
    event: bytes = ZERO
    intensity: float = 100.0
    parameter_map: list = field(default_factory=list)
    scatter: dict = field(default_factory=dict)
    command: tuple = ()
    props: dict = field(default_factory=dict)

    @property
    def loop(self):
        return self.loop_count != 0


@dataclass
class Placement:
    instrument: bytes
    start: int
    length: int
    asynchronous: bool


@dataclass
class Marker:
    guid: bytes
    position: int
    name: str
    length: int

    @property
    def region(self):
        return self.length > 0


@dataclass
class TransitionTimeline:
    length: int
    placements: list
    fade_out: int
    fade_in: int
    fade_out_curves: list
    fade_in_curves: list
    raw: bytes


@dataclass
class Transition:
    guid: bytes
    destination: bytes
    start: int
    end: int
    condition: Condition
    quantization: tuple
    chance: float
    kind: int
    timeline: TransitionTimeline | None


@dataclass
class Tempo:
    position: int
    bpm: float
    upper: int
    lower: int


@dataclass
class Timeline:
    guid: bytes
    placements: list
    markers: list
    transitions: list
    tempos: list
    controllers: list
    unknown: list


@dataclass
class Parameter:
    guid: bytes
    name: str
    flags: int
    kind: int
    minimum: float
    maximum: float
    default: float
    seek_speed: float
    labels: list

    @property
    def is_global(self):
        return bool(self.flags & PARAM_GLOBAL)


@dataclass
class Layout:
    guid: bytes
    parameter: bytes
    instruments: list
    controllers: list
    raw: int


@dataclass
class Controller:
    guid: bytes
    target: bytes
    curve: bytes
    prop: int
    source: bytes = ZERO


@dataclass
class Modulator:
    guid: bytes
    owner: bytes
    prop: int
    kind: int
    values: dict
    raw: bytes


@dataclass
class Bus:
    guid: bytes
    kind: str
    parent: bytes
    channels: int
    effects: list
    prefader: int
    volume: float
    pitch: float
    vcas: list
    raw: int


@dataclass
class Effect:
    guid: bytes
    kind: str
    dsp: int
    params: list
    send_to: bytes = ZERO
    level: float = 0.0
    bypass: bool = False
    sidechain_targets: list = field(default_factory=list)


@dataclass
class Vca:
    guid: bytes
    buses: list
    volume: float


@dataclass
class Event:
    guid: bytes
    snapshot: bytes
    timeline: bytes
    input_bus: bytes
    master_bus: bytes
    max_instances: int
    layouts: list
    priority: int
    cooldown: float
    tracks: list
    parameter_ids: list
    min_distance: float
    max_distance: float
    raw: dict
    banks: list = field(default_factory=list)


@dataclass
class Snapshot:
    guid: bytes
    priority: int
    entries: list
    intensity: float
    raw: bytes


@dataclass
class Bank:
    name: str
    guid: bytes
    subsounds: list
    codec: int
    format_version: int = FORMAT_VERSION
    events: dict = field(default_factory=dict)
    timelines: dict = field(default_factory=dict)
    instruments: dict = field(default_factory=dict)
    waveforms: dict = field(default_factory=dict)
    buses: dict = field(default_factory=dict)
    effects: dict = field(default_factory=dict)
    vcas: dict = field(default_factory=dict)
    parameters: dict = field(default_factory=dict)
    layouts: dict = field(default_factory=dict)
    controllers: dict = field(default_factory=dict)
    curves: dict = field(default_factory=dict)
    maps: dict = field(default_factory=dict)
    modulators: dict = field(default_factory=dict)
    snapshots: dict = field(default_factory=dict)
    props: dict = field(default_factory=dict)
    strings: dict = field(default_factory=dict)
    unknown: list = field(default_factory=list)


# ---------------------------------------------------------------- readers


def read_strings(stdt: bytes):
    """{GUID: path} from a STDT radix tree."""
    r = Reader(stdt)
    if r.take("I") != 1:
        raise ValueError("STDT: not a radix tree")
    nodes = r.array(lambda n: n.take("II"))
    guids = r.array(lambda n: n.guid())
    size = r.packed()
    pool = bytes(r.data[r.at : r.at + size])
    r.at += size

    def u24s():
        count = r.packed()
        values = [int.from_bytes(r.data[r.at + 3 * i : r.at + 3 * i + 3], "little") for i in range(count)]
        r.at += 3 * count
        return values

    leaves, parents = u24s(), u24s()
    paths = {}
    for guid, leaf in zip(guids, leaves, strict=True):
        parts, node = [], leaf
        while node not in (0, 0xFFFFFF):
            offset = nodes[node][0] & 0xFFFFFF
            if offset != 0xFFFFFF:
                parts.append(pool[offset : pool.index(0, offset)].decode("utf-8"))
            node = parents[node]
        paths[guid] = "".join(reversed(parts))
    return paths


def _parse_fsb5_header(data: bytes, at: int):
    """Parse already-plaintext FSB5 header + sample headers + optional name table starting at `at`."""
    _, version, count, headers, names_size, _size, codec = struct.unpack_from("<4sIIIIII", data, at)
    base = 0x3C if version == 1 else 0x40
    pos = at + base
    subsounds = []
    for index in range(count):
        mode = struct.unpack_from("<Q", data, pos)[0]
        pos += 8
        more = mode & 1
        rate = FSB_RATES.get((mode >> 1) & 0xF, 0)
        channels = FSB_CHANNELS[(mode >> 5) & 3]
        samples = (mode >> 34) & 0x3FFFFFFF
        vorbis_crc = 0
        layers = 1
        while more:
            word = struct.unpack_from("<I", data, pos)[0]
            more, size, kind = word & 1, (word >> 1) & 0xFFFFFF, (word >> 25) & 0x7F
            if kind == 1 and size >= 1:
                channels = data[pos + 4]
            elif kind == 2 and size >= 4:
                rate = struct.unpack_from("<I", data, pos + 4)[0]
            elif kind == 11 and size >= 4:
                vorbis_crc = struct.unpack_from("<I", data, pos + 4)[0]
            elif kind == 14 and size >= 4:
                layers = max(1, struct.unpack_from("<I", data, pos + 4)[0])
            pos += 4 + size
        subsounds.append(Subsound(index, "", rate, channels * layers, samples, vorbis_crc))
    if names_size > 0:
        names = at + base + headers
        for index, subsound in enumerate(subsounds):
            name_at = names + struct.unpack_from("<I", data, names + 4 * index)[0]
            subsound.name = data[name_at : data.index(0, name_at)].decode("utf-8")
    return subsounds, codec


def read_fsb5(data: bytes, start: int, end: int, fsb5_key: bytes | str | None = None):
    """The subsounds of the FSB5 in a SND chunk (incl. Vorbis setup CRC), and its codec (15: FMOD Vorbis).

    If the SND chunk is encrypted and `fsb5_key` is supplied, decrypts only the FSB5 header/name metadata
    prefix in-memory before parsing (never logs or stores the key).
    """
    aligned = (start + 31) & ~31
    for off in (aligned, start):
        if off + 4 <= end and data[off : off + 4] == b"FSB5":
            return _parse_fsb5_header(data, off)
    plain_at = data.find(b"FSB5", start, min(end, start + 64))
    if plain_at >= 0:
        return _parse_fsb5_header(data, plain_at)

    key_bytes = _normalize_key(fsb5_key)
    if key_bytes is not None:
        for off in (aligned, start):
            if off + 0x3C > end:
                continue
            head = decrypt_fsb5_bytes(memoryview(data)[off : min(end, off + 0x40)], key_bytes)
            if head[:4] != b"FSB5":
                continue
            _, version, _count, headers, names_size, _size, _codec = struct.unpack_from("<4sIIIIII", head, 0)
            base = 0x3C if version == 1 else 0x40
            meta_len = base + headers + names_size
            if off + meta_len > end:
                raise ValueError("Encrypted FSB5 metadata runs past SND chunk")
            dec_meta = decrypt_fsb5_bytes(memoryview(data)[off : off + meta_len], key_bytes)
            return _parse_fsb5_header(dec_meta, 0)
        raise ValueError("SND chunk does not contain a valid FSB5 header (wrong or missing encryption key)")

    raise ValueError("SND chunk does not contain a plaintext FSB5 header (bank may be encrypted; supply fsb5_key)")


def read_params(body: bytes):
    r = Reader(body)
    values = []
    for _ in range(r.take("I")):
        kind = r.take("I")
        if kind == 0:
            values.append(r.take("f"))
        elif kind == 1:
            values.append(r.take("i"))
        elif kind == 2:
            values.append(bool(r.take("B")))
        elif kind == 3:
            size = r.take("H")
            values.append(bytes(r.data[r.at : r.at + size]))
            r.at += size
        else:
            raise ValueError(f"PMEF: parameter type {kind}")
    return values


def read_condition(r: Reader, version=FORMAT_VERSION):
    size = r.take("I")
    end = r.at + size
    ops = []
    while r.at < end:
        word = r.take("I")
        op = word & 0xFF
        if op == OP_PARAMETER:
            parameter = r.guid()
            flags, low, high = r.take("Iff")
            ops.append(("parameter", parameter, flags, low, high))
        elif word in (OP_STOPPING, OP_STOPPING | COND_INVERT, OP_STOPPING | 0x1000):
            # A direct boolean AND (0x1003) appends the same positive
            # stopping predicate as a separate group joined by AND.
            ops.append(("stopping", bool(word & COND_INVERT)))
        elif op == OP_JOIN:
            ops.append(("join", word >> 8))
        elif op == OP_AND:
            ops.append(("and",))
        else:
            ops.append(("unknown", word))
    r.at = end
    return Condition(ops, version)


def read_reference(r: Reader):
    if r.packed() != 24:
        raise ValueError("bus reference: unexpected size")
    guid = r.guid()
    channels, _ = r.take("Ii")
    return guid, channels


def read_inst(body: bytes, version=FORMAT_VERSION):
    r = Reader(body)
    owner = r.guid()
    volume, pitch, loop_count, flag28, raw32, probability, delay_min, delay_max = r.take("ffiIIfff")
    r.at = 72
    raw72, raw76, max_voices = r.take("fIi")
    bus, channels = read_reference(r)
    raw110, trim, start_offset, raw122 = r.take("IIfI")
    trigger = read_condition(r, version)
    raw = {"cut": flag28, "raw32": raw32, "raw72": raw72, "raw76": raw76, "raw110": raw110, "raw122": raw122}
    return {
        "owner": owner, "volume": volume, "pitch": pitch, "loop_count": loop_count, "probability": probability,
        "delay": (delay_min, delay_max), "max_voices": max_voices, "bus": bus, "channels": channels,
        "trim": trim, "start_offset": start_offset, "trigger": trigger, "raw": raw,
    }


def read_props(entry):
    found = {}
    for body in entry.get(b"PROP", []):
        r = Reader(body)
        index, kind, fader = r.take("IHH")
        value_map = r.guid()
        controllers = r.array(lambda x: x.guid())
        modulators = r.array(lambda x: x.guid())
        found[index] = Prop(index, kind, bool(fader), value_map, controllers, modulators)
    return found


def read_placements(r: Reader, asynchronous):
    return r.array(lambda x: Placement(x.guid(), *x.take("II"), asynchronous))


def read_marker(r: Reader):
    guid, position = r.guid(), r.take("I")
    return Marker(guid, position, r.string(), r.take("I"))


def read_transition_timeline(body: bytes):
    r = Reader(body)
    length = r.take("I")
    placements = read_placements(r, True) + read_placements(r, False)
    r.array(lambda x: x.rest())
    fade_out, fade_in = r.take("II")
    fade_out_curves = r.array(lambda x: (x.guid(), x.guid()))
    fade_in_curves = r.array(lambda x: (x.guid(), x.guid()))
    return TransitionTimeline(length, placements, fade_out, fade_in, fade_out_curves, fade_in_curves, r.rest())


def read_modulator(body: bytes):
    r = Reader(body)
    r.take("H")
    guid, owner = r.guid(), r.guid()
    prop, kind = r.take("II")
    values = {}
    # FMOD 2.01 (0x87): 50B random / 90B AHDSR (payload at offset 46);
    # FMOD 2.03 (0x92): 54B random / 94B AHDSR (payload at offset 50).
    if kind == MOD_RANDOM and len(body) in (50, 54):
        r.at = len(body) - 4
        values["amount"] = r.take("f")
    elif kind == MOD_AHDSR and len(body) in (90, 94):
        names = (
            "initial", "peak", "sustain", "attack", "hold", "decay", "release",
            "attack_shape", "decay_shape", "release_shape", "final",
        )
        r.at = len(body) - 4 * len(names)
        values = dict(zip(names, r.take("f" * len(names)), strict=True))
    return Modulator(guid, owner, prop, kind, values, body[42:])


def read_bank(path: Path, fsb5_key: bytes | str | None = None) -> Bank:
    path = Path(path)
    data = path.read_bytes()
    if data[:4] != b"RIFF" or data[8:12] != b"FEV ":
        raise ValueError(f"{path}: not an FMOD Studio bank")
    top = {cid: (s, e) for cid, s, e in chunks(data, 12, len(data))}
    version = struct.unpack_from("<I", data, top[b"FMT "][0])[0]
    if version not in SUPPORTED_FORMAT_VERSIONS:
        supported = ", ".join(f"{v:#x}" for v in SUPPORTED_FORMAT_VERSIONS)
        raise ValueError(f"{path}: bank format {version:#x}, the reader knows {supported}")
    proj_start, proj_end = top[b"LIST"]
    proj = list_body(data, proj_start + 4, proj_end)
    subsounds, codec = read_fsb5(data, *top[b"SND "], fsb5_key=fsb5_key) if b"SND " in top else ([], 0)
    bank = Bank(path.stem, proj[b"BNKI"][:16], subsounds, codec, format_version=version)
    if proj.get(b"STDT"):
        bank.strings = read_strings(proj[b"STDT"])

    def items(list_kind, item_kind):
        for group in proj.get(list_kind, []):
            yield from group.get(item_kind, [])

    for cid, s, e in chunks(data, proj_start + 4, proj_end):
        if cid != b"LIST":
            continue
        kind = bytes(data[s : s + 4])
        if kind in (b"CTRS", b"CRVS", b"MPGS", b"WAVS"):
            read_flat_list(bank, data, s + 4, e)
        elif kind == b"SCFX":
            # In format 0x87, SCFX stores flat SCEF chunks directly rather than nested LIST SCFF items.
            for icid, is_, ie in chunks(data, s + 4, e):
                if icid == b"SCEF":
                    r = Reader(data[is_:ie])
                    guid = r.guid()
                    enabled = bool(r.take("B")) if r.at < r.end else False
                    targets = r.array(lambda x: x.guid()) if r.at < r.end else []
                    bank.effects[guid] = Effect(
                        guid, "sidechain", -2, [], bypass=False, sidechain_targets=targets if enabled else []
                    )
        elif kind not in READ_LISTS:
            count = sum(1 for inner, _, _ in chunks(data, s + 4, e) if inner != b"LCNT")
            if count:
                bank.unknown.append(f"{kind.decode()} ({count} objects)")

    def remember_props(guid, entry):
        props = read_props(entry)
        if props:
            bank.props[guid] = props

    for list_kind, item, head in (
        (b"IBSS", b"IBUS", b"IBSB"),
        (b"GBSS", b"GBUS", b"GBSB"),
        (b"MBSS", b"MBUS", b"MBSB"),
        (b"RBSS", b"RBUS", b"RBSB"),
    ):
        for entry in items(list_kind, item):
            r = Reader(entry[head])
            guid = r.guid()
            parent, _ = read_reference(r)
            b = Reader(entry[b"BUS "])
            # Format 0x87 uses a 1-byte raw prefix before channel count; 0x92 uses a 4-byte uint32.
            raw, channels = b.take("BI") if version <= FORMAT_VERSION_201 else b.take("II")
            pre = b.array(lambda x: x.guid())
            post = b.array(lambda x: x.guid())
            b.packed()
            volume, pitch = b.take("ff")
            vcas = b.array(lambda x: x.guid())
            bank.buses[guid] = Bus(guid, head.decode(), parent, channels, pre + post, len(pre), volume, pitch, vcas, raw)
            remember_props(guid, entry)

    def eff_bypass(entry):
        effb = entry.get(b"EFFB")
        return bool(effb and len(effb) >= 4 and struct.unpack_from("<I", effb, 0)[0] != 0)

    for entry in items(b"BEFX", b"BEFF"):
        r = Reader(entry[b"BEFB"])
        guid = r.guid()
        bank.effects[guid] = Effect(guid, "dsp", r.take("I"), read_params(entry[b"PMEF"]), bypass=eff_bypass(entry))
        remember_props(guid, entry)

    for entry in items(b"SEFX", b"SEFF"):
        r = Reader(entry[b"SEFB"])
        guid, send_to = r.guid(), r.guid()
        bank.effects[guid] = Effect(guid, "send", -1, [], send_to, r.take("f"), bypass=eff_bypass(entry))
        remember_props(guid, entry)

    for entry in items(b"SCFX", b"SCFF"):
        r = Reader(entry[b"SCEF"])
        guid = r.guid()
        enabled = bool(r.take("B")) if r.at < r.end else False
        targets = r.array(lambda x: x.guid()) if r.at < r.end else []
        bypass = eff_bypass(entry)
        bank.effects[guid] = Effect(
            guid, "sidechain", -2, [], bypass=bypass, sidechain_targets=targets if enabled and not bypass else []
        )

    # Plugin effect chunks (PEFX/PEFF, e.g. Resonance Audio): tolerate gracefully without failing parse.
    for entry in items(b"PEFX", b"PEFF"):
        pefb = entry.get(b"PEFB")
        if pefb and len(pefb) >= 16:
            guid = bytes(pefb[:16])
            bank.effects[guid] = Effect(guid, "plugin", -3, [], bypass=eff_bypass(entry))
            remember_props(guid, entry)

    for entry in items(b"VCAS", b"VCA "):
        r = Reader(entry[b"VCAB"])
        guid = r.guid()
        buses = r.array(lambda x: x.guid())
        r.packed()
        bank.vcas[guid] = Vca(guid, buses, r.take("f"))

    for entry in items(b"EVTS", b"EVNT"):
        r = Reader(entry[b"EVTB"])
        guid, snapshot, timeline, input_bus, master_bus = (r.guid() for _ in range(5))
        max_instances, flags, raw88, raw89 = r.take("iIBI")
        layouts = r.array(lambda x: x.guid())
        raw97, raw101, priority, cooldown, flags2 = r.take("IIIfI")
        tracks = r.array(lambda x: x.guid())
        parameter_ids = r.array(lambda x: x.take("Q"))
        r.array(lambda x: x.rest())
        # Format 0x92 stores event-level min/max distance here; 0x87 keeps them on DSP_PAN (default 1..20).
        min_distance, max_distance = r.take("ff") if r.at + 8 <= r.end else (1.0, 20.0)
        raw = {"flags": flags, "raw88": raw88, "raw89": raw89, "raw97": raw97, "raw101": raw101, "flags2": flags2}
        bank.events[guid] = Event(
            guid, snapshot, timeline, input_bus, master_bus, max_instances, layouts, priority,
            cooldown, tracks, parameter_ids, min_distance, max_distance, raw, [bank.name],
        )
        remember_props(guid, entry)

    for entry in items(b"SNAS", b"SNAP"):
        r = Reader(entry[b"SNAB"])
        guid = r.guid()
        priority = r.take("I")

        def change(x):
            raw = x.take("I")
            target = x.guid()
            prop, value = x.take("If")
            return target, prop, value, raw

        entries = r.array(change)
        r.take("BI")
        bank.snapshots[guid] = Snapshot(guid, priority, entries, r.take("f"), entry[b"SNAB"])
        remember_props(guid, entry)

    for entry in items(b"TLNS", b"TMLN"):
        r = Reader(entry[b"TLNB"])
        guid = r.guid()
        placements = read_placements(r, True) + read_placements(r, False)
        unknown = r.array(lambda x: x.rest())
        markers = r.array(read_marker)

        def tempo(x):
            x.guid()
            upper, lower, position, bpm = x.take("IIIf")
            return Tempo(position, bpm, upper, lower)

        tempos = r.array(tempo)
        transitions = []
        for group in entry.get(b"TRNS", []):
            for tran in group.get(b"TRAN", []):
                t = Reader(tran[b"TRNB"])
                tguid, destination = t.guid(), t.guid()
                start, end = t.take("II")
                condition = read_condition(t, version)
                unit, count, chance, kind = t.take("IIfI")
                timeline = read_transition_timeline(tran[b"TRTL"]) if tran.get(b"TRTL") else None
                transitions.append(
                    Transition(tguid, destination, start, end, condition, (unit, count), chance, kind, timeline)
                )
        controllers = Reader(entry[b"CTRO"]).array(lambda x: x.guid())
        bank.timelines[guid] = Timeline(guid, placements, markers, transitions, tempos, controllers, unknown)

    for entry in items(b"PRMS", b"PARM"):
        r = Reader(entry[b"PRMB"])
        guid = r.guid()
        flags, kind = r.take("II")
        name = r.string()
        minimum, maximum, default, seek = r.take("ffff")
        # Labeled parameter strings were added in FMOD 2.02 (0x87 stores 8 bytes of velocity/seek_down instead).
        labels = r.array(lambda x: x.string()) if version >= 0x90 else []
        bank.parameters[guid] = Parameter(guid, name, flags, kind, minimum, maximum, default, seek, labels)
        remember_props(guid, entry)

    for entry in items(b"PMLS", b"PMLO"):
        r = Reader(entry[b"PMLB"])
        guid, parameter = r.guid(), r.guid()
        instruments = r.array(lambda x: x.guid())
        controllers = Reader(entry[b"CTRO"]).array(lambda x: x.guid())
        bank.layouts[guid] = Layout(guid, parameter, instruments, controllers, r.take("I"))

    read_instruments(bank, items, remember_props)

    for timeline in bank.timelines.values():
        for guid in timeline.controllers:
            if guid in bank.controllers:
                bank.controllers[guid].source = timeline.guid
    for layout in bank.layouts.values():
        for guid in layout.controllers:
            if guid in bank.controllers:
                bank.controllers[guid].source = layout.guid

    for entry in items(b"MODS", b"MODU"):
        modulator = read_modulator(entry[b"MODB"])
        bank.modulators[modulator.guid] = modulator

    return bank


def read_instruments(bank, items, remember_props):
    def common(entry):
        return read_inst(entry[b"INST"], bank.format_version)

    def add(entry, inst):
        inst.props = read_props(entry)
        bank.instruments[inst.guid] = inst
        remember_props(inst.guid, entry)

    for entry in items(b"WAIS", b"WAIT"):
        r = Reader(entry[b"WAIB"])
        guid, waveform = r.guid(), r.guid()
        add(entry, Instrument(guid, "single", **common(entry), waveform=waveform))

    for list_kind, item, head, kind in ((b"MUIS", b"MUIT", b"MUIB", "multi"), (b"SPIS", b"SPIT", b"SPIB", "scatterer")):
        for entry in items(list_kind, item):
            r = Reader(entry[head])
            guid = r.guid()
            p = Reader(entry[b"PLST"])
            mode, _ = p.take("II")
            playlist = p.array(lambda x: (x.guid(), x.take("f")))
            inst = Instrument(guid, kind, **common(entry), playlist=playlist, playlist_mode=mode)
            if kind == "scatterer":
                names = (
                    "count", "raw20", "interval_min", "interval_max", "raw32", "spawn_rate",
                    "distance_min", "distance_max",
                )
                inst.scatter = dict(zip(names, r.take("IIffIfff"), strict=True))
            add(entry, inst)

    for entry in items(b"EVIS", b"EVIT"):
        r = Reader(entry[b"EVIB"])
        guid, event = r.guid(), r.guid()
        intensity = r.take("f")
        mapping = r.array(lambda x: (x.take("I"), x.guid(), x.take("I")))
        add(entry, Instrument(guid, "event", **common(entry), event=event, intensity=intensity,
                              parameter_map=mapping))

    for entry in items(b"CMDS", b"CMDI"):
        r = Reader(entry[b"CMDB"])
        guid = r.guid()
        command = r.take("I"), r.guid()
        add(entry, Instrument(guid, "command", **common(entry), command=command))


def read_flat_list(bank: Bank, data: bytes, start: int, end: int):
    for cid, s, e in chunks(data, start, end):
        r = Reader(data[s:e])
        if cid == b"CTRL":
            guid, target, curve = r.guid(), r.guid(), r.guid()
            bank.controllers[guid] = Controller(guid, target, curve, r.take("I"))
        elif cid == b"CURV":
            guid, _ = r.guid(), r.guid()

            def point(x):
                raw = x.take("I")
                x.at -= 4
                as_float = x.take("f")
                value, shape, kind = x.take("ffI")
                return raw, as_float, value, shape, kind

            bank.curves[guid] = r.array(point)
        elif cid == b"MAP ":
            guid = r.guid()
            bank.maps[guid] = r.array(lambda x: x.take("ff"))
        elif cid == b"WAV ":
            guid = r.guid()
            raw, _ = r.take("IH")
            subsound, mode = r.take("II")
            bank.waveforms[guid] = Waveform(guid, bank.name, subsound, mode, raw)


def curve_points(curve, timeline_source: bool):
    return [(float(p[0]) if timeline_source else p[1], p[2], p[3], p[4]) for p in curve]


def map_value(points, x):
    if x <= points[0][0]:
        return points[0][1]
    for (x0, y0), (x1, y1) in itertools.pairwise(points):
        if x <= x1:
            return y0 + (y1 - y0) * (x - x0) / (x1 - x0)
    return points[-1][1]


# ---------------------------------------------------------------- whole project

KINDS = (
    "events", "timelines", "instruments", "waveforms", "buses", "effects", "vcas", "parameters", "layouts",
    "controllers", "curves", "maps", "modulators", "snapshots", "props",
)


@dataclass
class Project:
    """All banks merged by GUID (Master first; an event lists all its banks)."""

    banks: list
    strings: dict
    by_kind: dict = field(default_factory=dict)

    @classmethod
    def from_folder(cls, folder: Path, fsb5_key: bytes | str | None = None):
        folder = Path(folder)
        strings_banks = sorted(folder.glob("*.strings.bank"))
        if not strings_banks:
            raise FileNotFoundError(f"No *.strings.bank found in {folder}")
        banks = [
            read_bank(p, fsb5_key=fsb5_key)
            for p in sorted(folder.glob("*.bank"))
            if not p.name.lower().endswith(".strings.bank")
        ]
        banks.sort(key=lambda b: b.name.lower() != "master")
        merged_strings = {}
        for sb in strings_banks:
            merged_strings.update(read_bank(sb).strings)
        project = cls(banks, merged_strings)
        for kind in KINDS:
            merged = {}
            for bank in banks:
                for guid, item in getattr(bank, kind).items():
                    if guid in merged and kind == "events":
                        merged[guid].banks.append(bank.name)
                    merged.setdefault(guid, item)
            project.by_kind[kind] = merged
        return project

    def __getattr__(self, name):
        if name in KINDS:
            return self.by_kind[name]
        raise AttributeError(name)

    def path(self, guid):
        return self.strings.get(guid, "")

    def bank(self, name):
        return next(b for b in self.banks if b.name == name)

    def subsound(self, waveform: Waveform):
        return self.bank(waveform.bank).subsounds[waveform.subsound]

    def total_subsounds(self):
        return sum(len(b.subsounds) for b in self.banks)

    def vorbis_setup_crcs(self):
        return Counter(s.vorbis_crc for b in self.banks for s in b.subsounds if s.vorbis_crc)

    def is_3d(self, event: Event):
        bus = self.buses.get(event.master_bus)
        return bus is not None and any(
            self.effects.get(g) is not None and self.effects[g].dsp in (DSP_PAN, DSP_OBJECTPAN) for g in bus.effects
        )

    def waveforms_of(self, guid, seen=None):
        seen = set() if seen is None else seen
        if guid in seen:
            return []
        seen.add(guid)
        inst = self.instruments.get(guid)
        if inst is None:
            return []
        found = [inst.waveform] if inst.kind == "single" else []
        for child, _ in inst.playlist:
            found += self.waveforms_of(child, seen)
        if inst.kind == "event" and inst.event in self.events:
            found += self.event_waveforms(self.events[inst.event], seen)
        return found

    def event_waveforms(self, event: Event, seen=None):
        seen = set() if seen is None else seen
        timeline = self.timelines.get(event.timeline)
        guids = [p.instrument for p in timeline.placements] if timeline else []
        for transition in timeline.transitions if timeline else []:
            if transition.timeline:
                guids += [p.instrument for p in transition.timeline.placements]
        for layout in event.layouts:
            guids += self.layouts[layout].instruments if layout in self.layouts else []
        found = []
        for guid in guids:
            found += self.waveforms_of(guid, seen)
        return found


def summary(project: Project):
    events = {g: e for g, e in project.events.items() if e.snapshot == ZERO}
    named = {g: e for g, e in events.items() if project.path(g)}
    crcs = project.vorbis_setup_crcs()
    versions = sorted({f"{b.format_version:#x}" for b in project.banks})
    print(f"{len(project.banks)} banks (+ strings, format {', '.join(versions)}): "
          + ", ".join(b.name for b in project.banks))
    print(f"events: {len(events)} ({len(named)} named, {len(events) - len(named)} nested), "
          f"snapshots: {len(project.snapshots)}, parameters: {len(project.parameters)}, vcas: {len(project.vcas)}")
    print(f"FSB5 subsounds: {project.total_subsounds()}, Vorbis setup CRCs ({len(crcs)}): "
          + ", ".join(f"0x{k:08x}({v}x)" for k, v in crcs.most_common()))


def main():
    import argparse

    parser = argparse.ArgumentParser(description="Inspect FMOD Studio 2.01/2.03 .bank files.")
    parser.add_argument("--banks", type=Path, required=True, help="StreamingAssets folder containing .bank files")
    parser.add_argument("--fsb5-key-env", help="Environment variable holding optional FSB5 encryption key")
    parser.add_argument("--unity-data-dir", type=Path, help="Unity *_Data folder (reads FMODStudioSettings.EncryptionKey in-memory)")
    args = parser.parse_args()
    key = resolve_fsb5_key(fsb5_key_env=args.fsb5_key_env, unity_data_dir=args.unity_data_dir)
    project = Project.from_folder(args.banks, fsb5_key=key)
    summary(project)


if __name__ == "__main__":
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")
    main()
