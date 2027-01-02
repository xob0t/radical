"""Self-contained unit tests for tools/fmod (fmod_bank.py, fmod_rules.py, compat/*.cs, passes/FmodRedirect.cs)."""

import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TESTS_DIR = Path(__file__).resolve().parent
FMOD_DIR = TESTS_DIR.parent
TOOLS_DIR = FMOD_DIR.parent
REPO_ROOT = TOOLS_DIR.parent

sys.path.insert(0, str(FMOD_DIR))
sys.path.insert(0, str(TOOLS_DIR / "recovered"))
import fmod_bank as fb  # noqa: E402
import fmod_rules as fr  # noqa: E402

try:
    import build as recovered_build  # noqa: E402
except ImportError:
    recovered_build = None


def _find_csc():
    if recovered_build is not None:
        c = recovered_build._find_csc()
        if c and Path(c).is_file():
            return Path(c)
    for name in ("csc", "mcs"):
        found = shutil.which(name)
        if found:
            return Path(found)
    return None


def _find_cecil():
    env = os.environ.get("RADICAL_CECIL")
    if env and Path(env).is_file():
        return Path(env)
    tc = REPO_ROOT / "work" / "recovered" / "bin" / "RecoveredRepairs" / "toolchain.json"
    if tc.is_file():
        try:
            p = Path(json.loads(tc.read_text(encoding="utf-8")).get("cecil", ""))
            if p.is_file():
                return p
        except Exception:
            pass
    return None


# ---------------------------------------------------------------- synthetic RIFF/FEV + FSB5 builders


def _guid(n: int) -> bytes:
    return n.to_bytes(16, "little")


def _packed(n: int) -> bytes:
    if n < 0x8000:
        return struct.pack("<H", n)
    return struct.pack("<HH", (n & 0x7FFF) | 0x8000, n >> 15)


def _str_packed(s: str) -> bytes:
    raw = s.encode("utf-8")
    return _packed(len(raw)) + raw


def _arr(items: list[bytes]) -> bytes:
    return _packed(len(items) << 1) + b"".join(_packed(len(it)) + it for it in items)


def _chunk(cid: bytes, body: bytes) -> bytes:
    pad = b"\x00" if (len(body) & 1) else b""
    return cid + struct.pack("<I", len(body)) + body + pad


def _list(kind: bytes, items: list[bytes]) -> bytes:
    return _chunk(b"LIST", kind + b"".join(items))


def _bus_ref(guid: bytes, channels: int = 2) -> bytes:
    return _packed(24) + guid + struct.pack("<Ii", channels, 0)


def _build_fsb5(subsounds: list[tuple[str, int, int, int, int]], codec: int = 15) -> bytes:
    """Build a valid FSB5 blob: list of (name, rate_idx_or_hz, channels, samples, vorbis_crc)."""
    rate_to_idx = {v: k for k, v in fb.FSB_RATES.items()}
    ch_to_idx = {1: 0, 2: 1, 6: 2, 8: 3}
    headers = bytearray()
    for _name, rate, channels, samples, crc in subsounds:
        r_idx = rate_to_idx.get(rate, 9)
        c_idx = ch_to_idx.get(channels, 1)
        has_more = 1 if crc else 0
        mode = has_more | (r_idx << 1) | (c_idx << 5) | (samples << 34)
        headers += struct.pack("<Q", mode)
        if crc:
            # Extra chunk kind=11 (Vorbis setup CRC), size=4, more=0
            word = (11 << 25) | (4 << 1) | 0
            headers += struct.pack("<II", word, crc)

    names = bytearray()
    if any(s[0] for s in subsounds):
        table_size = 4 * len(subsounds)
        offsets = []
        pool = bytearray()
        for name, *_ in subsounds:
            offsets.append(table_size + len(pool))
            pool += name.encode("utf-8") + b"\x00"
        for off in offsets:
            names += struct.pack("<I", off)
        names += pool

    data_bytes = b"\x00" * 16
    header = struct.pack(
        "<4sIIIIII",
        b"FSB5",
        1,
        len(subsounds),
        len(headers),
        len(names),
        len(data_bytes),
        codec,
    )
    header += b"\x00" * (0x3C - len(header))
    return header + bytes(headers) + bytes(names) + data_bytes


def _build_stdt(entries: list[tuple[bytes, str]]) -> bytes:
    """Build a valid STDT radix tree mapping {guid: path}."""
    # Node 0 is root; nodes 1..N are leaves with full strings in pool.
    pool = bytearray()
    nodes = [(0xFFFFFF, 0)]
    guids = []
    leaves = []
    parents = [0xFFFFFF]
    for idx, (guid, path) in enumerate(entries, start=1):
        off = len(pool)
        pool += path.encode("utf-8") + b"\x00"
        nodes.append((off, 0))
        guids.append(guid)
        leaves.append(idx)
        parents.append(0)

    def u24_arr(vals):
        return _packed(len(vals)) + b"".join(v.to_bytes(3, "little") for v in vals)

    body = bytearray()
    body += struct.pack("<I", 1)
    body += _arr([struct.pack("<II", a, b) for a, b in nodes])
    body += _arr(guids)
    body += _packed(len(pool)) + bytes(pool)
    body += u24_arr(leaves)
    body += u24_arr(parents)
    return bytes(body)


def _build_pmef(params: list) -> bytes:
    out = bytearray(struct.pack("<I", len(params)))
    for v in params:
        if isinstance(v, bool):
            out += struct.pack("<IB", 2, 1 if v else 0)
        elif isinstance(v, int):
            out += struct.pack("<Ii", 1, v)
        elif isinstance(v, float):
            out += struct.pack("<If", 0, v)
        elif isinstance(v, (bytes, bytearray)):
            out += struct.pack("<IH", 3, len(v)) + bytes(v)
    return bytes(out)


def _build_synthetic_bank(
    version: int,
    *,
    fsb5_key: bytes | None = None,
    include_plugin_fx: bool = False,
) -> tuple[bytes, bytes]:
    """Build synthetic (Master.bank, Master.strings.bank) for FORMAT_VERSION 0x87 or 0x92."""
    g_bank = _guid(1)
    g_root_bus = _guid(10)
    g_sfx_bus = _guid(11)
    g_ev_in = _guid(12)
    g_ev_master = _guid(13)
    g_vca = _guid(20)
    g_param = _guid(30)
    g_pan = _guid(40)
    g_sc = _guid(41)
    g_plugin = _guid(42)
    g_ev = _guid(50)
    g_tl = _guid(51)
    g_inst = _guid(52)
    g_wav = _guid(53)
    g_snap_ev = _guid(60)
    g_snap = _guid(61)
    g_mod_rand = _guid(70)
    g_mod_ahdsr = _guid(71)
    g_m1 = _guid(80)
    g_m2 = _guid(81)
    g_t1 = _guid(82)
    g_tran = _guid(83)

    is_201 = version <= fb.FORMAT_VERSION_201

    def make_bus_chunk(head_tag, item_tag, guid, parent, pre_fx, post_fx, vol, vcas):
        head = guid + _bus_ref(parent, 2)
        bus_hdr = struct.pack("<BI", 0, 2) if is_201 else struct.pack("<II", 0, 2)
        bus_body = (
            bus_hdr
            + _arr(pre_fx)
            + _arr(post_fx)
            + _packed(0)
            + struct.pack("<ff", vol, 0.0)
            + _arr(vcas)
        )
        return _list(item_tag, [_chunk(head_tag, head), _chunk(b"BUS ", bus_body)])

    mbss = _list(b"MBSS", [make_bus_chunk(b"MBSB", b"MBUS", g_root_bus, fb.ZERO, [], [], 0.0, [])])
    gbss = _list(
        b"GBSS",
        [
            make_bus_chunk(b"GBSB", b"GBUS", g_sfx_bus, g_root_bus, [g_sc] + ([g_plugin] if include_plugin_fx else []), [], -3.0, [g_vca]),
            make_bus_chunk(b"GBSB", b"GBUS", g_ev_master, g_ev_in, [g_pan], [], 0.0, []),
        ],
    )
    ibss = _list(b"IBSS", [make_bus_chunk(b"IBSB", b"IBUS", g_ev_in, g_sfx_bus, [], [], 0.0, [])])

    # DSP_PAN (type 27): 0x87 uses 22 params (no override flag at index 23); 0x92 uses 24 params (override=True at 23).
    pan_params = [0.0] * 22
    pan_params[0] = 2      # pan mode = 3D (non-zero)
    pan_params[11] = 0     # rolloff = inverse
    pan_params[12] = 3.5   # min distance
    pan_params[13] = 42.0  # max distance
    if not is_201:
        pan_params.extend([0.0, True])  # index 23: override = True
    befx = _list(
        b"BEFX",
        [
            _list(
                b"BEFF",
                [
                    _chunk(b"BEFB", g_pan + struct.pack("<I", fb.DSP_PAN)),
                    _chunk(b"PMEF", _build_pmef(pan_params)),
                ],
            )
        ],
    )

    # Sidechain effect: flat SCEF in 0x87, nested LIST SCFF in 0x92.
    scef_body = g_sc + struct.pack("<B", 1) + _arr([])
    if is_201:
        scfx = _list(b"SCFX", [_chunk(b"SCEF", scef_body)])
    else:
        scfx = _list(b"SCFX", [_list(b"SCFF", [_chunk(b"SCEF", scef_body)])])

    # Optional plugin effect chunk (PEFX/PEFF)
    pefx_chunks = []
    if include_plugin_fx:
        pefx_chunks.append(
            _list(b"PEFX", [_list(b"PEFF", [_chunk(b"PEFB", g_plugin + b"\x00" * 8)])])
        )

    vcas = _list(
        b"VCAS",
        [_list(b"VCA ", [_chunk(b"VCAB", g_vca + _arr([g_sfx_bus]) + _packed(0) + struct.pack("<f", 0.0))])],
    )

    # PRMB: 0x87 has 8 trailing bytes (no labels array); 0x92 has labels array.
    prmb_body = (
        g_param
        + struct.pack("<II", fb.PARAM_GLOBAL | (fb.PARAM_LABELED if not is_201 else 0), 0)
        + _str_packed("Intensity")
        + struct.pack("<ffff", 0.0, 2.0, 1.0, 0.0)
    )
    if is_201:
        prmb_body += struct.pack("<ff", 0.0, 0.0)
    else:
        prmb_body += _arr([_str_packed("Low"), _str_packed("Mid"), _str_packed("High")])
    prms = _list(b"PRMS", [_list(b"PARM", [_chunk(b"PRMB", prmb_body)])])

    # WAVS (flat list of WAV  entries: guid + raw(I) + pad(H) + subsound(I) + mode(I))
    wavs = _list(b"WAVS", [_chunk(b"WAV ", g_wav + struct.pack("<IHII", 0, 0, 0, 0))])

    # Single instrument (WAIS/WAIT/WAIB) pointing to g_wav
    inst_body = bytearray()
    inst_body += g_ev
    inst_body += struct.pack("<ffiIIfff", 0.0, 0.0, 1, 0, 0, 100.0, 0.0, 0.0)
    inst_body += b"\x00" * (72 - len(inst_body))
    inst_body += struct.pack("<fIi", 0.0, 0, 0)
    inst_body += _bus_ref(g_ev_master, 2)
    inst_body += struct.pack("<IIfI", 0, 0, 0.0, 0)
    inst_body += struct.pack("<I", 0)  # empty Condition
    sins = _list(
        b"WAIS",
        [
            _list(
                b"WAIT",
                [
                    _chunk(b"WAIB", g_inst + g_wav),
                    _chunk(b"INST", bytes(inst_body)),
                ],
            )
        ],
    )

    # Timeline with placement, 2 markers (1 destination, 1 region), 1 tempo, 1 loop transition
    placement = g_inst + struct.pack("<II", 0, 96000)
    m1 = g_m1 + struct.pack("<I", 48000) + _str_packed("cue_start") + struct.pack("<I", 0)
    m2 = g_m2 + struct.pack("<I", 48000) + _str_packed("loop_region") + struct.pack("<I", 48000)
    tempo = g_t1 + struct.pack("<IIIf", 3, 4, 0, 128.0)
    tlnb = (
        g_tl
        + _arr([])              # async placements
        + _arr([placement])     # sync placements
        + _arr([])              # unknown
        + _arr([m1, m2])        # markers
        + _arr([tempo])         # tempos
    )
    trnb = (
        g_tran
        + g_m1
        + struct.pack("<II", 96000, 96000)
        + struct.pack("<I", 0)  # empty condition
        + struct.pack("<IIfI", 0, 0, 100.0, 0)
    )
    tlns = _list(
        b"TLNS",
        [
            _list(
                b"TMLN",
                [
                    _chunk(b"TLNB", tlnb),
                    _list(b"TRNS", [_list(b"TRAN", [_chunk(b"TRNB", trnb)])]),
                    _chunk(b"CTRO", _arr([])),
                ],
            )
        ],
    )

    # Event (0x87 omits trailing min/max distance; 0x92 includes them)
    evtb = (
        g_ev + fb.ZERO + g_tl + g_ev_in + g_ev_master
        + struct.pack("<iIBI", 4, 0, 0, 0)
        + _arr([])
        + struct.pack("<IIIfI", 0, 0, 2, 0.0, 0)
        + _arr([])
        + _arr([])
        + _arr([])
    )
    if not is_201:
        evtb += struct.pack("<ff", 2.0, 30.0)

    ev_snap_body = (
        g_snap_ev + g_snap + fb.ZERO + fb.ZERO + fb.ZERO
        + struct.pack("<iIBI", 0, 0, 0, 0)
        + _arr([])
        + struct.pack("<IIIfI", 0, 0, 2, 0.0, 0)
        + _arr([])
        + _arr([])
        + _arr([])
    )
    if not is_201:
        ev_snap_body += struct.pack("<ff", 1.0, 20.0)

    evts = _list(b"EVTS", [_list(b"EVNT", [_chunk(b"EVTB", evtb)]), _list(b"EVNT", [_chunk(b"EVTB", ev_snap_body)])])

    # Snapshot
    snap_entry = struct.pack("<I", 0) + g_sfx_bus + struct.pack("<If", 0, -6.0)
    snab = g_snap + struct.pack("<I", 1) + _arr([snap_entry]) + struct.pack("<BIf", 0, 0, 100.0)
    snas = _list(b"SNAS", [_list(b"SNAP", [_chunk(b"SNAB", snab)])])

    # Modulators (0x87: 50B random, 90B AHDSR; 0x92: 54B random, 94B AHDSR)
    mod_pad = b"\x00" * (4 if is_201 else 8)
    mod_rand = struct.pack("<H", 0) + g_mod_rand + g_inst + struct.pack("<II", 0, fb.MOD_RANDOM) + mod_pad + struct.pack("<f", 4.5)
    ahdsr_vals = (0.0, 0.0, 0.0, 0.25, 0.0, 0.0, 1.5, 0.0, 0.0, 0.0, -80.0)
    mod_ahdsr = struct.pack("<H", 0) + g_mod_ahdsr + g_ev + struct.pack("<II", 0, fb.MOD_AHDSR) + mod_pad + struct.pack("<11f", *ahdsr_vals)
    mods = _list(b"MODS", [_list(b"MODU", [_chunk(b"MODB", mod_rand)]), _list(b"MODU", [_chunk(b"MODB", mod_ahdsr)])])

    # FSB5 audio chunk (optionally encrypted)
    fsb5 = _build_fsb5(
        [
            ("tone_mono", 48000, 1, 96000, 0x11223344),
            ("amb_stereo", 48000, 2, 192000, 0x55667788),
        ]
    )
    if fsb5_key is not None:
        fsb5 = fb.encrypt_fsb5_bytes(fsb5, fsb5_key)

    proj_items = [
        _chunk(b"BNKI", g_bank + b"\x00" * 16),
        mbss, gbss, ibss, befx, scfx, *pefx_chunks, vcas, prms, wavs, sins, tlns, evts, snas, mods,
    ]
    proj_list = _list(b"PROJ", proj_items)
    fmt_chunk = _chunk(b"FMT ", struct.pack("<I", version))

    # Align SND chunk payload so FSB5 starts on a 32-byte boundary inside the file (realistic bank layout).
    prefix = b"RIFF\x00\x00\x00\x00FEV " + fmt_chunk + proj_list + b"SND \x00\x00\x00\x00"
    pad_len = (32 - (len(prefix) % 32)) % 32
    snd_chunk = _chunk(b"SND ", (b"\x00" * pad_len) + fsb5)
    body = b"FEV " + fmt_chunk + proj_list + snd_chunk
    main_bank = b"RIFF" + struct.pack("<I", len(body)) + body

    # Master.strings.bank
    stdt = _build_stdt(
        [
            (g_root_bus, "bus:/"),
            (g_sfx_bus, "bus:/SFX"),
            (g_vca, "vca:/MasterVCA"),
            (g_ev, "event:/Test/CueEvent"),
            (g_snap_ev, "snapshot:/DuckSFX"),
        ]
    )
    str_proj = _list(b"PROJ", [_chunk(b"BNKI", _guid(2) + b"\x00" * 16), _chunk(b"STDT", stdt)])
    str_body = b"FEV " + fmt_chunk + str_proj
    strings_bank = b"RIFF" + struct.pack("<I", len(str_body)) + str_body

    return main_bank, strings_bank


def _build_synthetic_resources_assets(encryption_key: str) -> bytes:
    """Build a minimal Unity v22 SerializedFile containing a FMODStudioSettings MonoBehaviour."""
    def ustr(s: str) -> bytes:
        b = s.encode("utf-8")
        pad = (4 - (len(b) % 4)) % 4
        return struct.pack("<I", len(b)) + b + (b"\x00" * pad)

    # MonoBehaviour header: m_GameObject(12) + m_Enabled(4) + m_Script(12) + m_Name
    mb = bytearray()
    mb += b"\x00" * 12  # m_GameObject
    mb += struct.pack("<I", 1)  # m_Enabled
    mb += b"\x00" * 12  # m_Script
    mb += ustr("FMODStudioSettings")

    # Fields matching FMODUnity.Settings up to EncryptionKey (each bool aligned to 4 bytes)
    mb += struct.pack("<I", 0)      # HasSourceProject
    mb += struct.pack("<I", 0)      # HasPlatforms
    mb += ustr("")                  # SourceProjectPath
    mb += ustr("")                  # SourceBankPath
    mb += ustr("")                  # SourceBankPathUnformatted
    mb += struct.pack("<I", 5)      # BankRefreshCooldown
    mb += struct.pack("<I", 0)      # ShowBankRefreshWindow
    mb += struct.pack("<I", 0)      # AutomaticEventLoading
    mb += struct.pack("<I", 0)      # BankLoadType
    mb += struct.pack("<I", 0)      # AutomaticSampleLoading
    mb += ustr(encryption_key)      # EncryptionKey!

    obj_bytes = bytes(mb)

    # Build v22 SerializedFile header + metadata (big-endian header fields, little-endian metadata)
    meta = bytearray()
    meta += b"2021.3.0f1\x00"        # unity_version
    meta += struct.pack("<I", 19)    # target_platform (Win64)
    meta += struct.pack("<B", 0)     # enable_type_tree = False
    # 1 type entry (class_id = 114 MonoBehaviour)
    meta += struct.pack("<I", 1)
    meta += struct.pack("<iBBh", 114, 0, 0xFF, 0)  # class_id, is_stripped, script_type_index, extra
    meta += b"\x00" * 32             # script_id + old_type_hash (class_id == 114)
    # 1 object entry
    meta += struct.pack("<I", 1)
    while len(meta) & 3:
        meta.append(0)
    meta += struct.pack("<qQii", 1, 0, len(obj_bytes), 0)  # path_id, byte_start=0, byte_size, type_idx=0

    # Header (v22): 4+4+4+4 + 4 (endian+reserved) + 8+8+8+8 = 48 bytes
    data_offset = 48 + len(meta)
    file_size = data_offset + len(obj_bytes)
    header = struct.pack(
        ">IIIIB3sQQQQ",
        0, 0, 22, 0,
        0, b"\x00\x00\x00",
        len(meta), file_size, data_offset, 0,
    )
    return header + bytes(meta) + obj_bytes


# ---------------------------------------------------------------- unit tests


class FmodBankFormatTests(unittest.TestCase):
    def test_bus_distortion_keeps_level_order_and_bypass(self):
        bus, first, second = _guid(1), _guid(2), _guid(3)
        effects = {
            first: fb.Effect(first, "dsp", 9, [0.5]),
            second: fb.Effect(second, "dsp", 9, [0.25], bypass=True),
        }
        buses = {bus: fb.Bus(bus, "G", fb.ZERO, 2, [first, second], 1, 0, 0, [], 0)}
        project = fb.Project([], {}, {"buses": buses, "effects": effects})
        chain = fr.Builder(project).dynamics_for_bus(bus, record_sidechain=True)
        self.assertEqual([(d["kind"], d["order"], d["preFader"], d["bypass"], d["distortion"]) for d in chain],
                         [(2, 0, True, False, 0.5), (2, 1, False, True, 0.25)])

    def test_format_0x87_bank_and_markers_tempos_export(self):
        main_bank, strings_bank = _build_synthetic_bank(fb.FORMAT_VERSION_201, include_plugin_fx=True)
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            (t / "Master.bank").write_bytes(main_bank)
            (t / "Master.strings.bank").write_bytes(strings_bank)

            proj = fb.Project.from_folder(t)
            self.assertEqual(len(proj.banks), 1)
            self.assertEqual(proj.banks[0].format_version, 0x87)
            self.assertEqual(proj.banks[0].unknown, [])
            self.assertEqual(proj.total_subsounds(), 2)
            self.assertEqual(set(proj.vorbis_setup_crcs().keys()), {0x11223344, 0x55667788})

            # Modulators parsed at 0x87 50B/90B sizes
            mods = list(proj.banks[0].modulators.values())
            rand_mod = next(m for m in mods if m.kind == fb.MOD_RANDOM)
            ahdsr_mod = next(m for m in mods if m.kind == fb.MOD_AHDSR)
            self.assertAlmostEqual(rand_mod.values["amount"], 4.5, places=4)
            self.assertAlmostEqual(ahdsr_mod.values["attack"], 0.25, places=4)
            self.assertAlmostEqual(ahdsr_mod.values["release"], 1.5, places=4)

            # Plugin effect tolerated gracefully
            plugin_fx = [e for e in proj.banks[0].effects.values() if e.kind == "plugin"]
            self.assertEqual(len(plugin_fx), 1)

            # Export to events.json and verify markers, regions, tempos, 22-param DSP_PAN distances, clips
            out_json = t / "events.json"
            data, notes, _ = fr.write_events_json(t, out_json)
            parsed = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertEqual(parsed["banks"], ["Master"])
            self.assertEqual(len(parsed["buses"]), 2)
            self.assertEqual(len(parsed["vcas"]), 1)
            self.assertEqual(len(parsed["parameters"]), 1)
            self.assertEqual(len(parsed["snapshots"]), 1)
            self.assertEqual(len(parsed["clips"]), 1)

            ev = next(e for e in parsed["events"] if e["path"] == "event:/Test/CueEvent")
            self.assertTrue(ev["is3D"])
            self.assertAlmostEqual(ev["minDistance"], 3.5, places=4)
            self.assertAlmostEqual(ev["maxDistance"], 42.0, places=4)
            self.assertEqual(
                ev["markers"],
                [
                    {"name": "cue_start", "position": 48000},
                    {"name": "loop_region", "position": 48000, "region": True},
                ],
            )
            self.assertEqual(ev["tempos"], [{"position": 0, "bpm": 128.0, "upper": 3, "lower": 4}])
            self.assertEqual(len(ev["transitions"]), 1)
            self.assertEqual(ev["transitions"][0]["destination"], 48000)

    def test_format_0x92_bank_parsing(self):
        main_bank, strings_bank = _build_synthetic_bank(fb.FORMAT_VERSION)
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            (t / "Master.bank").write_bytes(main_bank)
            (t / "Master.strings.bank").write_bytes(strings_bank)

            proj = fb.Project.from_folder(t)
            self.assertEqual(proj.banks[0].format_version, 0x92)
            self.assertEqual(proj.banks[0].unknown, [])

            param = next(iter(proj.banks[0].parameters.values()))
            self.assertEqual(param.labels, ["Low", "Mid", "High"])

            data, _, _ = fr.export_events(t)
            ev = next(e for e in data["events"] if e["path"] == "event:/Test/CueEvent")
            self.assertAlmostEqual(ev["minDistance"], 3.5, places=4)
            self.assertAlmostEqual(ev["maxDistance"], 42.0, places=4)
            self.assertEqual(data["parameters"][0]["labels"], ["Low", "Mid", "High"])

    def test_encrypted_fsb5_roundtrip_and_key_redaction(self):
        key = b"SYNTHETIC-TEST-KEY-DO-NOT-LEAK"
        plain = b"FSB5" + bytes(range(64))
        enc = fb.encrypt_fsb5_bytes(plain, key)
        self.assertNotEqual(enc[:4], b"FSB5")
        self.assertEqual(fb.decrypt_fsb5_bytes(enc, key), plain)

        # Verify key wrapping across lengths longer than len(key)
        long_plain = b"FSB5" + bytes(i & 0xFF for i in range(256))
        long_enc = fb.encrypt_fsb5_bytes(long_plain, key)
        self.assertEqual(fb.decrypt_fsb5_bytes(long_enc, key), long_plain)

        main_bank, strings_bank = _build_synthetic_bank(fb.FORMAT_VERSION_201, fsb5_key=key)
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            (t / "Master.bank").write_bytes(main_bank)
            (t / "Master.strings.bank").write_bytes(strings_bank)

            # Missing key fails cleanly
            with self.assertRaises(ValueError):
                fb.Project.from_folder(t)

            # Wrong key fails cleanly and NEVER leaks the key in the exception message
            wrong = "WRONG-SECRET-KEY-999"
            with self.assertRaises(ValueError) as ctx:
                fb.Project.from_folder(t, fsb5_key=wrong)
            self.assertNotIn(wrong, str(ctx.exception))

            # Explicit key succeeds
            proj = fb.Project.from_folder(t, fsb5_key=key)
            self.assertEqual(proj.total_subsounds(), 2)
            self.assertEqual(proj.banks[0].subsounds[0].name, "tone_mono")

            # Env-var key succeeds and key NEVER appears in events.json
            env_name = "RADICAL_TEST_FSB5_KEY_UNIT"
            os.environ[env_name] = key.decode("ascii")
            try:
                out_json = t / "events.json"
                fr.write_events_json(t, out_json, fsb5_key_env=env_name)
                raw_json = out_json.read_text(encoding="utf-8")
                self.assertNotIn(key.decode("ascii"), raw_json)
            finally:
                os.environ.pop(env_name, None)

    def test_read_fsb5_key_from_synthetic_resources_assets(self):
        expected_key = "SYNTHETIC-UNITY-ASSETS-KEY-42"
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            (t / "resources.assets").write_bytes(_build_synthetic_resources_assets(expected_key))
            extracted = fb.read_fsb5_key_from_unity_data(t)
            self.assertEqual(extracted, expected_key.encode("utf-8"))

    def test_fmod_rules_expected_assertions_and_post_build_hook(self):
        main_bank, strings_bank = _build_synthetic_bank(fb.FORMAT_VERSION_201)
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            (t / "Master.bank").write_bytes(main_bank)
            (t / "Master.strings.bank").write_bytes(strings_bank)

            hook_called = []

            def custom_hook(data, project, notes):
                hook_called.append(len(project.banks))
                data["customRuleApplied"] = True

            data, _, _ = fr.export_events(
                t,
                expected={"banks": 1, "events": 1, "snapshots": 1, "buses": 2, "vcas": 1, "parameters": 1, "clips": 1},
                post_build=custom_hook,
            )
            self.assertEqual(hook_called, [1])
            self.assertTrue(data["customRuleApplied"])

            with self.assertRaises(ValueError):
                fr.export_events(t, expected={"banks": 99})

    def test_event_master_automated_filters(self):
        bank = fb.Bank("Synthetic", _guid(1), [], 15)
        ev, master, layout, param, ctrl, curve, table, lp, hp, bypass = map(_guid, range(2, 12))
        bank.strings = {ev: "event:/Filtered"}
        bank.buses[master] = fb.Bus(master, "GBSB", fb.ZERO, 2, [lp, bypass, hp], 3, 0, 0, [], 0)
        bank.effects[lp] = fb.Effect(lp, "dsp", 3, [500, 2])
        bank.effects[bypass] = fb.Effect(bypass, "dsp", 5, [50, 1], bypass=True)
        bank.effects[hp] = fb.Effect(hp, "dsp", 5, [180, 1])
        bank.props[lp] = {fb.PROP_EFFECT: fb.Prop(fb.PROP_EFFECT, 0, False, table, [ctrl], [])}
        bank.parameters[param] = fb.Parameter(param, "Open", 0, 0, 0, 1, 0, 0, [])
        bank.layouts[layout] = fb.Layout(layout, param, [], [ctrl], 0)
        bank.controllers[ctrl] = fb.Controller(ctrl, lp, curve, fb.PROP_EFFECT)
        bank.maps[table] = [(0, 10), (1, 100), (2, 400)]
        bank.curves[curve] = [(0, 0, 0, 0, 0), (0, 1, 2, 0, 0)]
        bank.events[ev] = fb.Event(ev, fb.ZERO, fb.ZERO, fb.ZERO, master, 0, [layout], 0, 0, [], [], 0, 0, {})
        project = fb.Project([bank], bank.strings, {k: getattr(bank, k) for k in fb.KINDS})
        event = fr.Builder(project).build()["events"][0]
        self.assertEqual(event["lowPass"], {"cutoff": 500, "resonance": 2, "automation": 0})
        self.assertEqual(event["highPass"], {"cutoff": 180, "resonance": 1})
        self.assertEqual(event["automation"][0]["parameter"], 0)
        self.assertEqual(event["automation"][0]["x"], [0, 0.5, 1])
        self.assertEqual(event["automation"][0]["y"], [10, 100, 400])

    def test_muted_nested_pruning_preserves_recursive_snapshots(self):
        bank = fb.Bank("Synthetic", _guid(1), [], 15)
        root_bus = _guid(10)
        p_in, p_master = _guid(11), _guid(12)
        t_plain, t_direct_snap, t_nested_snap = _guid(13), _guid(14), _guid(15)
        for bg, kind, parent, vol in (
            (root_bus, "MBSB", fb.ZERO, 0.0),
            (p_in, "IBSB", root_bus, 0.0),
            (p_master, "GBSB", p_in, 0.0),
            (t_plain, "GBSB", p_master, -80.0),
            (t_direct_snap, "GBSB", p_master, -80.0),
            (t_nested_snap, "GBSB", p_master, -80.0),
        ):
            bank.buses[bg] = fb.Bus(bg, kind, parent, 2, [], 0, vol, 0.0, [], 0)

        snap_guid = _guid(20)
        bank.snapshots[snap_guid] = fb.Snapshot(snap_guid, 1, [], 100.0, b"")

        ev_snap = _guid(30)
        bank.events[ev_snap] = fb.Event(ev_snap, snap_guid, fb.ZERO, fb.ZERO, fb.ZERO, 0, [], 0, 0.0, [], [], 0.0, 0.0, {})
        ev_plain = _guid(31)
        tl_plain = _guid(41)
        bank.timelines[tl_plain] = fb.Timeline(tl_plain, [], [], [], [], [], [])
        bank.events[ev_plain] = fb.Event(ev_plain, fb.ZERO, tl_plain, fb.ZERO, fb.ZERO, 0, [], 0, 0.0, [], [], 0.0, 0.0, {})

        ev_mid = _guid(32)
        tl_mid = _guid(42)
        inst_mid_snap = _guid(52)
        bank.instruments[inst_mid_snap] = fb.Instrument(
            inst_mid_snap, "event", ev_mid, 0.0, 0.0, 0, 100.0, (0.0, 0.0), 0, fb.ZERO, 2, 0, 0.0, fb.Condition([]), {},
            event=ev_snap,
        )
        bank.timelines[tl_mid] = fb.Timeline(tl_mid, [fb.Placement(inst_mid_snap, 0, 48000, False)], [], [], [], [], [])
        bank.events[ev_mid] = fb.Event(ev_mid, fb.ZERO, tl_mid, fb.ZERO, fb.ZERO, 0, [], 0, 0.0, [], [], 0.0, 0.0, {})

        ev_parent = _guid(33)
        tl_parent = _guid(43)
        i_plain, i_direct, i_nested = _guid(61), _guid(62), _guid(63)
        for ig, tbus, target_ev in (
            (i_plain, t_plain, ev_plain),
            (i_direct, t_direct_snap, ev_snap),
            (i_nested, t_nested_snap, ev_mid),
        ):
            bank.instruments[ig] = fb.Instrument(
                ig, "event", ev_parent, 0.0, 0.0, 0, 100.0, (0.0, 0.0), 0, tbus, 2, 0, 0.0, fb.Condition([]), {},
                event=target_ev,
            )
        bank.timelines[tl_parent] = fb.Timeline(
            tl_parent,
            [
                fb.Placement(i_plain, 0, 48000, False),
                fb.Placement(i_direct, 0, 48000, False),
                fb.Placement(i_nested, 0, 48000, False),
            ],
            [], [], [], [], [],
        )
        bank.events[ev_parent] = fb.Event(
            ev_parent, fb.ZERO, tl_parent, p_in, p_master, 0, [], 0, 0.0,
            [t_plain, t_direct_snap, t_nested_snap], [], 0.0, 0.0, {},
        )
        bank.strings = {
            root_bus: "bus:/",
            ev_snap: "snapshot:/TestSnap",
            ev_parent: "event:/TestParent",
        }
        proj = fb.Project([bank], bank.strings, {k: getattr(bank, k) for k in fb.KINDS})
        data = fr.Builder(proj).build()
        parent = next(e for e in data["events"] if e["path"] == "event:/TestParent")
        self.assertEqual(len(parent["placements"]), 2)
        kinds = sorted(data["instruments"][pl["instrument"]]["kind"] for pl in parent["placements"])
        self.assertEqual(kinds, [3, 4])

    def test_condition_invert_flag_parsing_and_export(self):
        """OP_PARAMETER bit 0x100 sets invert=True and exports 'invert'; 0x5020/0x5220 omit it."""
        g_p0, g_p1 = _guid(100), _guid(101)

        def encode_condition(entries: list[tuple[bytes, int, float, float]]) -> bytes:
            ops = bytearray()
            for idx, (param_guid, flags, low, high) in enumerate(entries):
                ops += struct.pack("<I", fb.OP_PARAMETER) + param_guid + struct.pack("<Iff", flags, low, high)
                if idx > 0:
                    ops += struct.pack("<I", fb.OP_AND)
            return struct.pack("<I", len(ops)) + bytes(ops)

        # Direct read_condition + Condition.parameters() checks
        cond_inv = fb.read_condition(fb.Reader(encode_condition([(g_p0, 0x5120, 0.0, 0.0)])))
        self.assertEqual(cond_inv.parameters(), [(g_p0, 0.0, 0.0, True)])

        cond_norm_5020 = fb.read_condition(fb.Reader(encode_condition([(g_p0, 0x5020, 0.0, 0.0)])))
        self.assertEqual(cond_norm_5020.parameters(), [(g_p0, 0.0, 0.0, False)])

        cond_norm_5220 = fb.read_condition(fb.Reader(encode_condition([(g_p0, 0x5220, 1.0, 3.0)])))
        self.assertEqual(cond_norm_5220.parameters(), [(g_p0, 1.0, 3.0, False)])
        stopping, running = [fb.read_condition(fb.Reader(struct.pack("<II", 4, word))) for word in (3, 0x103)]
        self.assertIsNone(running.parameters())

        cond_mixed = fb.read_condition(
            fb.Reader(encode_condition([(g_p0, 0x5020, 0.0, 1.0), (g_p1, 0x5120, 2.0, 5.0)]))
        )
        self.assertEqual(cond_mixed.parameters(), [(g_p0, 0.0, 1.0, False), (g_p1, 2.0, 5.0, True)])

        # Builder export checks: inverted transitions/placements emit "invert", non-inverted omit it (zero diff).
        bank = fb.Bank("Synthetic", _guid(1), [fb.Subsound(0, "s0", 48000, 2, 96000, 0)], 15)
        root_bus, ev_in, ev_master = _guid(10), _guid(11), _guid(12)
        for bg, kind, parent in ((root_bus, "MBSB", fb.ZERO), (ev_in, "IBSB", root_bus), (ev_master, "GBSB", ev_in)):
            bank.buses[bg] = fb.Bus(bg, kind, parent, 2, [], 0, 0.0, 0.0, [], 0)

        bank.parameters[g_p0] = fb.Parameter(g_p0, "State", 0, 0, 0.0, 10.0, 0.0, 0.0, [])
        bank.parameters[g_p1] = fb.Parameter(g_p1, "Mode", fb.PARAM_DISCRETE, 0, 0.0, 5.0, 0.0, 0.0, [])

        g_wav = _guid(20)
        bank.waveforms[g_wav] = fb.Waveform(g_wav, "Synthetic", 0, 0, 0)

        g_ev, g_tl = _guid(30), _guid(31)
        g_l0, g_l1 = _guid(32), _guid(33)
        g_i_norm, g_i_inv, g_i_sheet_inv = _guid(40), _guid(41), _guid(42)

        for ig, cond in ((g_i_norm, cond_norm_5020), (g_i_inv, cond_inv), (g_i_sheet_inv, cond_mixed)):
            bank.instruments[ig] = fb.Instrument(
                ig, "single", g_ev, 0.0, 0.0, 0, 100.0, (0.0, 0.0), 0, ev_master, 2, 0, 0.0, cond, {}, waveform=g_wav
            )

        bank.layouts[g_l0] = fb.Layout(g_l0, g_p0, [], [], 0)
        bank.layouts[g_l1] = fb.Layout(g_l1, g_p1, [g_i_sheet_inv], [], 0)

        g_m0, g_m1 = _guid(50), _guid(51)
        markers = [fb.Marker(g_m0, 0, "A", 0), fb.Marker(g_m1, 48000, "B", 0)]
        transitions = [
            fb.Transition(_guid(60), g_m1, 0, 48000, cond_inv, (0, 0), 100.0, 0, None),
            fb.Transition(_guid(61), g_m0, 48000, 96000, cond_norm_5020, (0, 0), 100.0, 0, None),
            fb.Transition(_guid(62), g_m0, 48000, 96000, cond_norm_5220, (0, 0), 100.0, 0, None),
            fb.Transition(_guid(63), g_m1, 0, 48000, cond_mixed, (0, 0), 100.0, 0, None),
            fb.Transition(_guid(64), g_m1, 0, 48000, stopping, (0, 0), 100.0, 0, None),
            fb.Transition(_guid(65), g_m0, 48000, 48000, running, (0, 0), 100.0, 2, None),
        ]
        bank.timelines[g_tl] = fb.Timeline(
            g_tl,
            [fb.Placement(g_i_norm, 0, 48000, False), fb.Placement(g_i_inv, 48000, 48000, False)],
            markers,
            transitions,
            [],
            [],
            [],
        )
        bank.events[g_ev] = fb.Event(
            g_ev, fb.ZERO, g_tl, ev_in, ev_master, 0, [g_l0, g_l1], 0, 0.0, [], [], 1.0, 20.0, {}, ["Synthetic"]
        )
        bank.strings = {root_bus: "bus:/", g_ev: "event:/CondTest"}

        proj = fb.Project([bank], bank.strings, {k: getattr(bank, k) for k in fb.KINDS})
        data = fr.Builder(proj).build()
        ev = next(e for e in data["events"] if e["path"] == "event:/CondTest")

        # Transitions: inverted has "invert", non-inverted (0x5020 / 0x5220) omits "invert"
        self.assertEqual(ev["transitions"][0].get("invert"), [True])
        self.assertNotIn("invert", ev["transitions"][1])
        self.assertNotIn("invert", ev["transitions"][2])
        self.assertEqual(ev["transitions"][3].get("invert"), [False, True])
        self.assertEqual(ev["transitions"][1]["exclusiveMaximum"], [False])
        self.assertEqual(ev["transitions"][2]["exclusiveMaximum"], [True])
        self.assertTrue(ev["transitions"][4]["stopping"])
        self.assertNotIn("invertStopping", ev["transitions"][4])
        self.assertTrue(ev["transitions"][5]["stopping"])
        self.assertTrue(ev["transitions"][5]["invertStopping"])

        # Placements (sync trigger + parameter sheet): inverted has "invert", normal omits it
        self.assertNotIn("invert", ev["placements"][0])
        self.assertEqual(ev["placements"][1].get("invert"), [True])
        self.assertEqual(ev["placements"][2].get("invert"), [False, True])
        self.assertEqual(ev["placements"][2]["exclusiveMaximum"], [False, False])
        builder = fr.Builder(proj)
        raw = encode_condition([(g_p0, 0x5020, 0.0, 2.0)])[4:] + struct.pack("<I", 0x1003)
        joined = fb.read_condition(fb.Reader(struct.pack("<I", len(raw)) + raw))
        gate = builder.conditions(joined, {g_p0: 0})
        self.assertEqual(gate, {"parameters": [0], "minimum": [0], "maximum": [2],
                                "exclusiveMaximum": [False], "stopping": True})
        builder.conditions(fb.Condition([("join", 0x11), ("unknown", 0x99)]), {})
        self.assertEqual(builder.notes["condition group 0x11 approximated as conjunction"], 1)
        self.assertEqual(builder.notes["unsupported condition word 0x99 left out"], 1)


class FmodCSharpRuntimeTests(unittest.TestCase):
    def _run_csharp_harness(self, name: str, sources: list[Path], expected_token: str, unsafe: bool = True):
        csc = _find_csc()
        if csc is None:
            self.skipTest("C# compiler (csc/mcs) not available")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / f"{name}.exe"
            cmd = [str(csc), "-nologo", "-langversion:5", "-debug+", "-optimize-", "-warnaserror+", f"-out:{exe}"]
            if unsafe:
                cmd.append("-unsafe+")
            cmd.extend(str(s) for s in sources)
            build = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, f"csc failed for {name}:\n{build.stdout}\n{build.stderr}")
            run_cmd = [str(exe)] if os.name == "nt" else ["mono", str(exe)]
            res = subprocess.run(run_cmd, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, f"{name} failed:\n{res.stdout}\n{res.stderr}")
            self.assertIn(expected_token, res.stdout)

    def _core_compat_sources(self):
        compat = FMOD_DIR / "compat"
        return [compat / f"Fmod{n}.cs" for n in ("Config", "Json", "Runtime", "Native", "Instance")]

    def test_fmod_json_deserializer_csharp5(self):
        csc = _find_csc()
        if csc is None:
            self.skipTest("C# compiler (csc/mcs) not available")
        main_bank, strings_bank = _build_synthetic_bank(fb.FORMAT_VERSION_201)
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            (t / "Master.bank").write_bytes(main_bank)
            (t / "Master.strings.bank").write_bytes(strings_bank)
            out_json = t / "events.json"
            fr.write_events_json(t, out_json)

            driver = t / "FmodJsonTest.cs"
            exe = t / "FmodJsonTest.exe"
            driver.write_text(
                r"""
using System;
using System.IO;
using Radical.Fmod;

static class FmodJsonTest
{
    static void Assert(bool cond, string msg) { if (!cond) throw new Exception("ASSERT: " + msg); }
    static int Main(string[] args)
    {
        FmodData partial = FmodJson.Deserialize("{\"events\":[]}");
        Assert(partial.banks != null && partial.banks.Length == 0, "banks non-null");
        Assert(partial.events != null && partial.events.Length == 0, "events non-null");
        Assert(partial.snapshots != null && partial.snapshots.Length == 0, "snapshots non-null");
        Assert(partial.buses != null && partial.buses.Length == 0, "buses non-null");
        Assert(partial.vcas != null && partial.vcas.Length == 0, "vcas non-null");
        Assert(partial.parameters != null && partial.parameters.Length == 0, "parameters non-null");
        Assert(partial.instruments != null && partial.instruments.Length == 0, "instruments non-null");
        Assert(partial.clips != null && partial.clips.Length == 0, "clips non-null");

        FmodEventData filtered = FmodJson.Deserialize(
            "{\"events\":[{\"lowPass\":{\"cutoff\":150,\"resonance\":2,\"automation\":1}," +
            "\"highPass\":{\"cutoff\":220}}]}").events[0];
        Assert(filtered.lowPass.cutoff == 150f && filtered.lowPass.resonance == 2f && filtered.lowPass.automation == 1,
               "event low-pass automation");
        Assert(filtered.highPass.cutoff == 220f && filtered.highPass.resonance == 1f && filtered.highPass.automation == -1,
               "static event high-pass defaults");

        bool threw = false;
        try { FmodJson.Deserialize("{\"events\":[]} junk"); }
        catch (FormatException) { threw = true; }
        Assert(threw, "trailing garbage must throw");

        threw = false;
        try { FmodJson.Deserialize("null junk"); }
        catch (FormatException) { threw = true; }
        Assert(threw, "trailing garbage after null must throw");

        // Alias support: tempo/timeSignatureUpper/timeSignatureLower, marker region flag, and optional invert arrays
        FmodData aliases = FmodJson.Deserialize(
            "{\"events\":[{\"markers\":[{\"name\":\"m\",\"position\":1000,\"region\":true}]," +
            "\"placements\":[{\"parameters\":[0],\"minimum\":[0],\"maximum\":[0]}," +
            "{\"parameters\":[0,1],\"minimum\":[0,2],\"maximum\":[0,5],\"invert\":[false,true]}]," +
            "\"transitions\":[{\"start\":0,\"end\":48000,\"destination\":48000,\"parameters\":[0],\"minimum\":[0],\"maximum\":[0],\"invert\":[true]}," +
            "{\"start\":48000,\"end\":96000,\"destination\":0,\"parameters\":[0],\"minimum\":[0],\"maximum\":[0]}]," +
            "\"tempos\":[{\"position\":0,\"tempo\":140,\"timeSignatureUpper\":6,\"timeSignatureLower\":8}]}]}");
        Assert(aliases.events[0].markers[0].region, "marker.region");
        Assert(aliases.events[0].placements[0].invert != null && aliases.events[0].placements[0].invert.Length == 0, "placement missing invert normalized empty");
        Assert(aliases.events[0].placements[1].invert.Length == 2 && !aliases.events[0].placements[1].invert[0] && aliases.events[0].placements[1].invert[1], "placement invert parsed");
        Assert(aliases.events[0].transitions[0].invert.Length == 1 && aliases.events[0].transitions[0].invert[0], "transition invert parsed");
        Assert(aliases.events[0].transitions[1].invert != null && aliases.events[0].transitions[1].invert.Length == 0, "transition missing invert normalized empty");
        Assert(Math.Abs(aliases.events[0].tempos[0].bpm - 140f) < 1e-4f, "tempo alias");
        Assert(aliases.events[0].tempos[0].upper == 6 && aliases.events[0].tempos[0].lower == 8, "timeSig aliases");

        // Synthetic 0x87 exported events.json round-trip
        FmodData full = FmodJson.Deserialize(File.ReadAllText(args[0]));
        Assert(full.banks.Length == 1 && full.banks[0] == "Master", "banks");
        Assert(full.buses.Length == 2, "buses");
        Assert(full.vcas.Length == 1, "vcas");
        Assert(full.parameters.Length == 1, "parameters");
        Assert(full.clips.Length == 1, "clips");
        FmodEventData cue = null;
        for (int i = 0; i < full.events.Length; i++)
            if (full.events[i].path == "event:/Test/CueEvent") cue = full.events[i];
        Assert(cue != null, "CueEvent found");
        Assert(cue.markers.Length == 2 && !cue.markers[0].region && cue.markers[1].region, "markers round-trip");
        Assert(cue.tempos.Length == 1 && Math.Abs(cue.tempos[0].bpm - 128f) < 1e-4f, "tempos round-trip");
        Console.WriteLine("FMOD_JSON_OK");
        return 0;
    }
}
""",
                encoding="utf-8",
            )
            cmd = [str(csc), "-nologo", "-langversion:5", "-optimize+", "-warnaserror+", f"-out:{exe}", str(FMOD_DIR / "compat" / "FmodJson.cs"), str(driver)]
            build = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            run_cmd = [str(exe), str(out_json)] if os.name == "nt" else ["mono", str(exe), str(out_json)]
            res = subprocess.run(run_cmd, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn("FMOD_JSON_OK", res.stdout)

    def test_resume_fade_csharp5(self):
        self._run_csharp_harness(
            "ResumeFade",
            self._core_compat_sources() + [TESTS_DIR / "ResumeFade.cs"],
            "RESUME_FADE_OK",
        )

    def test_voice_revive_csharp5(self):
        self._run_csharp_harness(
            "VoiceRevive",
            self._core_compat_sources() + [TESTS_DIR / "VoiceRevive.cs"],
            "VOICE_REVIVE_OK",
        )

    def test_timeline_fmod_pause_csharp5(self):
        self._run_csharp_harness(
            "TimelineFmodPause",
            [FMOD_DIR / "compat" / "FmodConfig.cs", FMOD_DIR / "compat" / "TimelineFmod.cs", TESTS_DIR / "TimelineFmodPause.cs"],
            "TIMELINE_FMOD_PAUSE_OK",
            unsafe=False,
        )

    def test_fmod_201_features_csharp5(self):
        self._run_csharp_harness(
            "Fmod201Features",
            self._core_compat_sources() + [TESTS_DIR / "Fmod201Features.cs"],
            "FMOD_201_FEATURES_OK",
        )

    def test_fmod_redirect_compiles_csharp5(self):
        csc = _find_csc()
        cecil = _find_cecil()
        if csc is None or cecil is None:
            self.skipTest("csc or Mono.Cecil.dll not available (set RADICAL_CECIL or run build.py tools)")
        with tempfile.TemporaryDirectory() as tmp:
            dll = Path(tmp) / "FmodRedirect.dll"
            cmd = [
                str(csc), "-nologo", "-langversion:5", "-warnaserror+",
                "-target:library", f"-out:{dll}", f"-r:{cecil}",
                str(FMOD_DIR / "passes" / "FmodRedirect.cs"),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)


if __name__ == "__main__":
    unittest.main()
