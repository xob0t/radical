"""unityfs.py + UnityFS support in engine_classes.py and persistent_calls.py."""
import lzma
import struct
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
sys.path.insert(0, str(HERE))
import engine_classes as ec  # noqa: E402
import persistent_calls as pc  # noqa: E402
import unityfs  # noqa: E402
from test_persistent_calls import call, monobehaviour, monoscript, serialized_file  # noqa: E402


def _lz4_compress_literal_only(data):
    """Valid raw LZ4 block consisting of a single literal run (no matches)."""
    n = len(data)
    if n == 0:
        return b""
    out = bytearray()
    if n < 15:
        out.append(n << 4)
    else:
        out.append(0xF0)
        rem = n - 15
        while rem >= 255:
            out.append(255)
            rem -= 255
        out.append(rem)
    out.extend(data)
    return bytes(out)


def _lzma_compress_unity(data):
    """UnityFS raw LZMA block: 5-byte props header (lc=3, lp=0, pb=2, dict_size) + raw LZMA1 stream."""
    dict_size = 1 << 16
    props = struct.pack("<BI", (2 * 5 + 0) * 9 + 3, dict_size)
    filt = {"id": lzma.FILTER_LZMA1, "lc": 3, "lp": 0, "pb": 2, "dict_size": dict_size}
    comp = lzma.LZMACompressor(format=lzma.FORMAT_RAW, filters=[filt])
    return props + comp.compress(data) + comp.flush()


def make_unityfs(entries, *, fmt=7, block_size=256, block_comp=0, header_comp=0,
                 info_at_end=False, pad_start=False):
    """Build a synthetic UnityFS bundle from [(entry_path, bytes), ...]."""
    stream = bytearray()
    meta_entries = []
    for path, payload in entries:
        meta_entries.append((len(stream), len(payload), 4, path))
        stream.extend(payload)
    stream_bytes = bytes(stream)

    blocks = []
    data_chunks = []
    for off in range(0, max(1, len(stream_bytes)), block_size):
        raw = stream_bytes[off:off + block_size]
        if block_comp == 0:
            packed = raw
        elif block_comp == 1:
            packed = _lzma_compress_unity(raw)
        elif block_comp in (2, 3):
            packed = _lz4_compress_literal_only(raw)
        else:
            raise ValueError(block_comp)
        blocks.append((len(raw), len(packed), block_comp))
        data_chunks.append(packed)

    info = bytearray(b"\0" * 16)
    info.extend(struct.pack(">i", len(blocks)))
    for uncomp, comp, bflags in blocks:
        info.extend(struct.pack(">IIH", uncomp, comp, bflags))
    info.extend(struct.pack(">i", len(meta_entries)))
    for eoff, esize, eflags, epath in meta_entries:
        info.extend(struct.pack(">QQI", eoff, esize, eflags))
        info.extend(epath.encode("utf-8") + b"\0")
    info_bytes = bytes(info)

    if header_comp == 0:
        packed_info = info_bytes
    elif header_comp == 1:
        packed_info = _lzma_compress_unity(info_bytes)
    elif header_comp in (2, 3):
        packed_info = _lz4_compress_literal_only(info_bytes)
    else:
        raise ValueError(header_comp)

    flags = header_comp | (0x80 if info_at_end else 0) | (0x200 if pad_start else 0)
    prefix = b"UnityFS\0" + struct.pack(">I", fmt) + b"5.x.x\0" + b"2020.3.36f1\0"
    hdr_end = len(prefix) + 20
    if fmt >= 7:
        hdr_pad = (-hdr_end) % 16
    else:
        hdr_pad = 0
    blob = b"".join(data_chunks)

    if info_at_end:
        data_pos = hdr_end + hdr_pad
        start_pad = ((-data_pos) % 16) if pad_start else 0
        total = data_pos + start_pad + len(blob) + len(packed_info)
        body = b"\0" * hdr_pad + b"\0" * start_pad + blob + packed_info
    else:
        after_info = hdr_end + hdr_pad + len(packed_info)
        start_pad = ((-after_info) % 16) if pad_start else 0
        total = after_info + start_pad + len(blob)
        body = b"\0" * hdr_pad + packed_info + b"\0" * start_pad + blob

    return prefix + struct.pack(">QIII", total, len(packed_info), len(info_bytes), flags) + body


class UnityFSTests(unittest.TestCase):
    def test_lz4_matches_and_overlap(self):
        # Literal "abc" (3), match off=3 len=6 ("abcabc") -> "abcabcabc"
        pkt = bytes([0x32]) + b"abc" + struct.pack("<H", 3)
        self.assertEqual(unityfs._lz4_decompress_pure(pkt, 9), b"abcabcabc")

    def test_bundle_variants_and_slice_reads(self):
        a = b"alpha-" * 100
        b = bytes(range(256)) * 3
        variants = [
            dict(fmt=6, block_comp=0, header_comp=0, info_at_end=False, pad_start=False),
            dict(fmt=7, block_comp=2, header_comp=3, info_at_end=False, pad_start=True),
            dict(fmt=7, block_comp=3, header_comp=2, info_at_end=True, pad_start=True),
            dict(fmt=7, block_comp=1, header_comp=1, info_at_end=False, pad_start=False),
        ]
        with tempfile.TemporaryDirectory() as td:
            for i, kw in enumerate(variants):
                with self.subTest(variant=i, **kw):
                    p = Path(td) / f"data{i}.unity3d"
                    p.write_bytes(make_unityfs([("CAB-abc/level0", a), ("sharedassets0.assets", b)],
                                               block_size=128, **kw))
                    with unityfs.UnityFS(p, block_cache_size=2) as fs:
                        e_a = fs.find_entry("level0")
                        e_b = fs.find_entry("SHAREDASSETS0.ASSETS")
                        self.assertIsNotNone(e_a)
                        self.assertIsNotNone(e_b)
                        self.assertEqual(fs.read_entry(e_a), a)
                        self.assertEqual(fs.read_entry(e_b), b)
                        self.assertEqual(fs.read_slice(e_a, 100, 220), a[100:320])
                        self.assertEqual(fs.read_slice(e_b, 200, 300), b[200:500])
                        self.assertEqual(fs.read_slice(e_b, len(b), 16), b"")

    def test_engine_classes_and_persistent_calls_in_data_unity3d(self):
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            shared = serialized_file([
                (10, pc.MONO_SCRIPT, monoscript("Room", "", "Assembly-CSharp.dll")),
                (11, 108, b"\0" * 8),  # Light
            ])
            event = struct.pack("<i", 2)
            event += call((0, 20), "UnityEngine.GameObject, UnityEngine.CoreModule", "SetActive", mode=6)
            event += call((0, 21), "Room, Assembly-CSharp", "EnterRoom", mode=1)
            level0 = serialized_file([
                (20, 1, b"\0" * 8),  # GameObject
                (21, pc.MONO_BEHAVIOUR, monobehaviour((1, 10), event)),
                (22, 199, b"\0" * 8),  # ParticleSystemRenderer
            ], externals=["sharedassets0.assets"])
            bundle = make_unityfs([
                ("sharedassets0.assets", shared),
                ("level0", level0),
                ("level0.resS", b"\xff" * 64),
            ], fmt=7, block_comp=2, header_comp=3, pad_start=True)
            (d / "data.unity3d").write_bytes(bundle)

            names, unreadable = ec.scan(d)
            self.assertEqual(unreadable, [])
            self.assertEqual(names, [
                "UnityEngine.GameObject",
                "UnityEngine.Light",
                "UnityEngine.MonoBehaviour",
                "UnityEngine.MonoScript",
                "UnityEngine.ParticleSystemRenderer",
            ])

            targets, unresolved = pc.scan(d)
            self.assertEqual(unresolved, [])
            self.assertEqual(sorted(targets), [
                ("Assembly-CSharp", "Room", "EnterRoom"),
                ("UnityEngine.CoreModule", "UnityEngine.GameObject", "SetActive"),
            ])
            self.assertIsNone(pc.uses_ui_toolkit(d))

    def test_uses_ui_toolkit_inside_data_unity3d(self):
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            shared = serialized_file([
                (10, pc.MONO_SCRIPT, monoscript("UIDocument", "UnityEngine.UIElements",
                                                "UnityEngine.UIElementsModule.dll")),
            ])
            (d / "data.unity3d").write_bytes(make_unityfs([("sharedassets0.assets", shared)], block_comp=2))
            self.assertEqual(pc.uses_ui_toolkit(d), ("UnityEngine.UIElements.UIDocument", "UnityEngine.UIElementsModule"))

    def test_loose_file_overrides_bundle_entry(self):
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            bundled = serialized_file([(1, 108, b"\0" * 8)])  # Light
            loose = serialized_file([(1, 198, b"\0" * 8)])  # ParticleSystem
            (d / "data.unity3d").write_bytes(make_unityfs([("level0", bundled)]))
            (d / "level0").write_bytes(loose)
            names, unreadable = ec.scan(d)
            self.assertEqual(unreadable, [])
            self.assertEqual(names, ["UnityEngine.ParticleSystem"])

    def test_corrupt_bundle_and_corrupt_entry_reported(self):
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            (d / "data.unity3d").write_bytes(b"NotUnityFS\0\0")
            names, unreadable = ec.scan(d)
            self.assertEqual(names, [])
            self.assertEqual([n for n, _ in unreadable], ["data.unity3d"])
            targets, unresolved = pc.scan(d)
            self.assertEqual(targets, {})
            self.assertEqual([u[0] for u in unresolved], ["data.unity3d"])

            # Valid header/metadata, but corrupt trailing LZ4 data block: persistent_calls reports it.
            shared = serialized_file([(10, pc.MONO_SCRIPT, monoscript("Room", "", "Assembly-CSharp.dll"))])
            good = bytearray(make_unityfs([("sharedassets0.assets", shared)], block_size=64, block_comp=2))
            # Corrupt the first byte of the final LZ4 block (turn literal-only token into an invalid 0-offset match).
            with tempfile.TemporaryDirectory() as probe:
                pp = Path(probe) / "p.unity3d"
                pp.write_bytes(bytes(good))
                with unityfs.UnityFS(pp) as fs:
                    last_blk_off = fs.blocks[-1][2]
            good[last_blk_off] = 0x0F
            good[last_blk_off + 1] = 0x00
            good[last_blk_off + 2] = 0x00
            (d / "data.unity3d").write_bytes(bytes(good))
            targets, unresolved = pc.scan(d)
            self.assertEqual(targets, {})
            self.assertEqual([u[0] for u in unresolved], ["sharedassets0.assets"])

    def test_duplicate_basename_entries_all_scanned_and_nested_not_shadowed(self):
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            cab_shared = serialized_file([
                (1, 108, b"\0" * 8),  # Light
                (10, pc.MONO_SCRIPT, monoscript("NestedScript", "", "Assembly-CSharp.dll")),
                (20, pc.MONO_BEHAVIOUR, monobehaviour(
                    (0, 10), struct.pack("<i", 1) + call((0, 20), "NestedScript, Assembly-CSharp", "NestedCall"))),
            ])
            root_shared = serialized_file([
                (1, 198, b"\0" * 8),  # ParticleSystem
                (10, pc.MONO_SCRIPT, monoscript("RootScript", "", "Assembly-CSharp.dll")),
            ])
            loose_shared = serialized_file([
                (10, pc.MONO_SCRIPT, monoscript("LooseScript", "", "Assembly-CSharp.dll")),
            ])
            level0 = serialized_file([
                # Explicit nested path must resolve to CAB-A/sharedassets0.assets, NOT shadowed by loose root file.
                (30, pc.MONO_BEHAVIOUR, monobehaviour(
                    (1, 10), struct.pack("<i", 1) + call((0, 30), "", "FromNested"))),
                # archive:/... external uses basename (matching AssetDatabase::external_name) -> hits loose root file.
                (31, pc.MONO_BEHAVIOUR, monobehaviour(
                    (2, 10), struct.pack("<i", 1) + call((0, 31), "", "FromArchive"))),
            ], externals=["CAB-A/sharedassets0.assets", "archive:/CAB-B/sharedassets0.assets"])
            (d / "data.unity3d").write_bytes(make_unityfs([
                ("CAB-A/sharedassets0.assets", cab_shared),
                ("sharedassets0.assets", root_shared),
                ("level0", level0),
            ]))
            (d / "sharedassets0.assets").write_bytes(loose_shared)

            names, unreadable = ec.scan(d)
            self.assertEqual(unreadable, [])
            # Both nested CAB-A/sharedassets0.assets (Light) and loose root sharedassets0.assets are scanned;
            # bundled root sharedassets0.assets (ParticleSystem) is overridden by the loose root file.
            self.assertIn("UnityEngine.Light", names)
            self.assertNotIn("UnityEngine.ParticleSystem", names)

            targets, unresolved = pc.scan(d)
            self.assertEqual(unresolved, [])
            self.assertEqual(sorted(targets), [
                ("Assembly-CSharp", "LooseScript", "FromArchive"),
                ("Assembly-CSharp", "NestedScript", "FromNested"),
                ("Assembly-CSharp", "NestedScript", "NestedCall"),
            ])

    def test_nested_loose_file_overrides_nested_bundle_entry(self):
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            bundled_nested = serialized_file([
                (1, 108, b"\0" * 8),  # Light
                (10, pc.MONO_SCRIPT, monoscript("BundledNested", "", "Assembly-CSharp.dll")),
            ])
            loose_nested = serialized_file([
                (1, 198, b"\0" * 8),  # ParticleSystem
                (10, pc.MONO_SCRIPT, monoscript("LooseNested", "", "Assembly-CSharp.dll")),
            ])
            level0 = serialized_file([
                (30, pc.MONO_BEHAVIOUR, monobehaviour(
                    (1, 10), struct.pack("<i", 1) + call((0, 30), "", "Trigger"))),
            ], externals=["cab-a/SHAREDASSETS0.ASSETS"])
            (d / "data.unity3d").write_bytes(make_unityfs([
                ("CAB-A/sharedassets0.assets", bundled_nested),
                ("level0", level0),
            ]))
            (d / "CAB-A").mkdir()
            (d / "CAB-A" / "sharedassets0.assets").write_bytes(loose_nested)

            names, unreadable = ec.scan(d)
            self.assertEqual(unreadable, [])
            self.assertIn("UnityEngine.ParticleSystem", names)
            self.assertNotIn("UnityEngine.Light", names)

            targets, unresolved = pc.scan(d)
            self.assertEqual(unresolved, [])
            self.assertEqual(sorted(targets), [("Assembly-CSharp", "LooseNested", "Trigger")])

    def test_case_insensitive_loose_precedence(self):
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            bundled_shared = serialized_file([
                (10, pc.MONO_SCRIPT, monoscript("Bundled", "", "Assembly-CSharp.dll")),
            ])
            loose_shared = serialized_file([
                (10, pc.MONO_SCRIPT, monoscript("Loose", "", "Assembly-CSharp.dll")),
            ])
            level0 = serialized_file([
                (20, pc.MONO_BEHAVIOUR, monobehaviour(
                    (1, 10), struct.pack("<i", 1) + call((0, 20), "", "Trigger"))),
            ], externals=["SHAREDASSETS0.ASSETS"])
            (d / "data.unity3d").write_bytes(make_unityfs([
                ("sharedassets0.assets", bundled_shared),
                ("level0", level0),
            ]))
            (d / "sharedassets0.assets").write_bytes(loose_shared)
            targets, unresolved = pc.scan(d)
            self.assertEqual(unresolved, [])
            self.assertEqual(sorted(targets), [("Assembly-CSharp", "Loose", "Trigger")])

    def test_blocks_overlapping_trailing_info_rejected(self):
        # Build a valid info_at_end bundle, then truncate 1 byte between data and footer so blocks overlap info_at.
        raw = make_unityfs([("level0", b"abcdef")], fmt=7, block_size=64, block_comp=0, info_at_end=True)
        # Re-read info_comp from header to splice out 1 byte of the payload before the footer.
        pos = 8 + 4 + len(b"5.x.x\0") + len(b"2020.3.36f1\0")
        total, info_comp, info_uncomp, flags = struct.unpack_from(">QIII", raw, pos)
        corrupt = bytearray(raw[:len(raw) - info_comp - 1] + raw[len(raw) - info_comp:])
        struct.pack_into(">Q", corrupt, pos, total - 1)
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "overlap.unity3d"
            p.write_bytes(bytes(corrupt))
            with self.assertRaises(unityfs.UnityFSError):
                unityfs.UnityFS(p)

    def test_lzma_oversized_and_huge_dict_rejected(self):
        packed = _lzma_compress_unity(b"abcdef")
        with self.assertRaises(unityfs.UnityFSError):
            unityfs._lzma_decompress_block(packed, 3)
        huge_dict = bytearray(packed)
        struct.pack_into("<I", huge_dict, 1, 256 << 20)
        with self.assertRaises(unityfs.UnityFSError):
            unityfs._lzma_decompress_block(bytes(huge_dict), 6)


if __name__ == "__main__":
    unittest.main()
