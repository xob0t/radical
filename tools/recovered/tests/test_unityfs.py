"""unityfs.py + UnityFS support in engine_classes.py and persistent_calls.py."""
import lzma
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
sys.path.insert(0, str(HERE))
import build  # noqa: E402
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
    """Build a synthetic UnityFS bundle from [(entry_path, bytes[, flags]), ...]."""
    stream = bytearray()
    meta_entries = []
    for item in entries:
        if len(item) == 3:
            path, payload, eflags = item
        else:
            path, payload = item
            eflags = 4
        meta_entries.append((len(stream), len(payload), eflags, path))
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

    def test_large_uncompressed_block_over_64mib_direct_seek(self):
        """Uncompressed (method == 0) blocks > 64 MiB are valid and read_slice() seeks directly without caching."""
        big_size = (64 << 20) + 4096
        head_magic = b"HEAD_SENTINEL_01"
        tail_offset = (64 << 20) + 2048
        tail_magic = b"TAIL_PAST_64MIB!"
        info = bytearray(b"\0" * 16)
        info.extend(struct.pack(">i", 1))
        info.extend(struct.pack(">IIH", big_size, big_size, 0))  # uncompressed > 64 MiB
        info.extend(struct.pack(">i", 1))
        info.extend(struct.pack(">QQI", 0, big_size, 4))
        info.extend(b"CAB-big\0")
        info_bytes = bytes(info)

        prefix = b"UnityFS\0" + struct.pack(">I", 7) + b"5.x.x\0" + b"6000.0.60f1\0"
        hdr_end = len(prefix) + 20
        hdr_pad = (-hdr_end) % 16
        data_at = hdr_end + hdr_pad + len(info_bytes)
        total = data_at + big_size
        header = prefix + struct.pack(">QIII", total, len(info_bytes), len(info_bytes), 0) + b"\0" * hdr_pad + info_bytes

        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "huge.bundle"
            with open(p, "wb") as f:
                f.write(header)
                f.seek(data_at)
                f.write(head_magic)
                f.seek(data_at + tail_offset)
                f.write(tail_magic)
                f.seek(total - 1)
                f.write(b"\0")

            with unityfs.UnityFS(p) as fs:
                entries = fs.serialized_entries()
                self.assertEqual([e.path for e in entries], ["CAB-big"])
                entry = entries[0]
                self.assertEqual(fs.read_slice(entry, 0, len(head_magic)), head_magic)
                self.assertEqual(fs.read_slice(entry, tail_offset, len(tail_magic)), tail_magic)
                # Direct seek must never cache uncompressed blocks in the LRU cache.
                self.assertEqual(len(fs._cache), 0)

            # Uncompressed block with comp != uncomp must still be rejected.
            bad_uncomp = bytearray(header)
            # Patch comp field of the single block inside info_bytes.
            blk_pos = hdr_end + hdr_pad + 16 + 4
            struct.pack_into(">IIH", bad_uncomp, blk_pos, big_size, big_size - 1, 0)
            p_bad1 = Path(td) / "bad_uncomp.bundle"
            with open(p_bad1, "wb") as f:
                f.write(bad_uncomp)
                f.seek(total - 1)
                f.write(b"\0")
            with self.assertRaises(unityfs.UnityFSError):
                unityfs.UnityFS(p_bad1)

            # Compressed (LZ4) block with uncomp > 64 MiB must still be rejected.
            bad_lz4 = bytearray(header)
            struct.pack_into(">IIH", bad_lz4, blk_pos, big_size, 16, 2)
            p_bad2 = Path(td) / "bad_lz4.bundle"
            with open(p_bad2, "wb") as f:
                f.write(bad_lz4)
                f.seek(total - 1)
                f.write(b"\0")
            with self.assertRaises(unityfs.UnityFSError):
                unityfs.UnityFS(p_bad2)

    def test_serialized_entries_flags_4_cab_and_skip_non_serialized(self):
        """serialized_entries() discovers AssetBundle CAB-* / BuildPlayer-* entries via flags & 4 while
        skipping .resS / .resource sidecars and unflagged non-serialized blobs."""
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "assetbundle.bundle"
            p.write_bytes(make_unityfs([
                ("CAB-a1b2c3d4", b"cab", 4),
                ("CAB-a1b2c3d4.sharedAssets", b"shared", 4),
                ("BuildPlayer-MainMenu", b"scene", 4),
                ("CAB-a1b2c3d4.resS", b"stream", 0),
                ("CAB-a1b2c3d4.resource", b"audio", 0),
                ("flagged.resS", b"stream2", 4),
                ("raw-blob", b"blob", 0),
                ("level0", b"legacy", 0),
            ]))
            with unityfs.UnityFS(p) as fs:
                got = [e.path for e in fs.serialized_entries()]
                self.assertEqual(got, [
                    "BuildPlayer-MainMenu",
                    "CAB-a1b2c3d4",
                    "CAB-a1b2c3d4.sharedAssets",
                    "level0",
                ])

    def test_addressables_streaming_assets_engine_classes_and_persistent_calls(self):
        """Addressables .bundle files under StreamingAssets/** (including stripped '0.0.0' versions,
        embedded TypeTrees, cross-bundle MonoScripts, Object-mode arg_types, >4 parallel bundles, and
        large uncompressed texture bundles without class 114) are scanned accurately and deterministically."""

        def make_bundle_serialized(objects, externals=(), *, unity_version="0.0.0", type_trees=True):
            classes = sorted({c for _, c, _ in objects})
            meta = unity_version.encode("utf-8") + b"\0" + struct.pack("<I", 19) + (b"\1" if type_trees else b"\0")
            meta += struct.pack("<i", len(classes))
            for c in classes:
                meta += struct.pack("<ib", c, 0) + struct.pack("<h", 0 if c == pc.MONO_BEHAVIOUR else -1)
                if c == pc.MONO_BEHAVIOUR:
                    meta += b"\x11" * 16
                meta += b"\x22" * 16
                if type_trees:
                    # 1 format-22 node (32 bytes) + 4-byte string table + 1 dependency int32.
                    meta += struct.pack("<ii", 1, 4) + b"\0" * 32 + b"abc\0" + struct.pack("<ii", 1, 42)
            meta += struct.pack("<i", len(objects))
            data, starts = b"", []
            for _, _, body in objects:
                data += b"\0" * ((-len(data)) % 8)
                starts.append(len(data))
                data += body
            for (path_id, class_id, body), start in zip(objects, starts):
                meta += b"\0" * ((-(48 + len(meta))) % 4)
                meta += struct.pack("<qqIi", path_id, start, len(body), classes.index(class_id))
            meta += struct.pack("<i", 0)  # script types
            meta += struct.pack("<i", len(externals))
            for name in externals:
                meta += b"\0" + b"\0" * 16 + struct.pack("<i", 0) + name.encode("utf-8") + b"\0"
            meta += struct.pack("<i", 0) + b"\0"  # ref types, user info
            data_offset = 48 + len(meta)
            data_offset += (-data_offset) % 16
            header = struct.pack(">IIII", 0, 0, 22, 0) + b"\0\0\0\0" + struct.pack(
                ">IQQQ", len(meta), data_offset + len(data), data_offset, 0)
            return (header + meta).ljust(data_offset, b"\0") + data

        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            # Minimal bootstrap root (like a Unity 6 Addressables build).
            (d / "globalgamemanagers.assets").write_bytes(serialized_file([
                (5, pc.MONO_SCRIPT, monoscript("LooseScript", "Game", "Assembly-CSharp.dll")),
            ]))
            (d / "level0").write_bytes(serialized_file([(1, 1, b"\0" * 8)]))

            aa_dir = d / "StreamingAssets" / "aa" / "StandaloneWindows64"
            aa_dir.mkdir(parents=True)

            # 1. Dedicated MonoScript bundle (stripped 0.0.0 + embedded TypeTrees).
            cab_mono = make_bundle_serialized([
                (100, 142, b"\0" * 8),  # AssetBundle
                (101, pc.MONO_SCRIPT, monoscript("DoorController", "Game.World", "Assembly-CSharp.dll")),
                (102, pc.MONO_SCRIPT, monoscript("AudioCue", "Game.Audio", "Assembly-CSharp.dll")),
            ])
            (aa_dir / "monoscripts_all.bundle").write_bytes(make_unityfs([
                ("CAB-1111mono", cab_mono, 4),
            ], block_comp=2, header_comp=3, pad_start=True))

            # 2. Prefab bundle referencing CAB-1111mono + engine classes absent from bootstrap scene.
            cab_prefab = make_bundle_serialized([
                (200, 142, b"\0" * 8),   # AssetBundle
                (201, 66, b"\0" * 8),    # CompositeCollider2D
                (202, 231, b"\0" * 8),   # SpringJoint2D
                (203, 165, b"\0" * 8),   # AudioHighPassFilter
                (204, 221, b"\0" * 8),   # AnimatorOverrideController
                (210, pc.MONO_BEHAVIOUR, monobehaviour((1, 101))),  # DoorController in CAB-1111mono
            ], externals=["archive:/CAB-1111mono/CAB-1111mono"])
            (aa_dir / "prefabs_all.bundle").write_bytes(make_unityfs([
                ("CAB-2222prefab", cab_prefab, 4),
                ("CAB-2222prefab.resS", b"\xaa" * 128, 0),
            ], block_comp=3, header_comp=2, info_at_end=True))

            # 3. Scene bundle with cross-bundle calls, intra-bundle calls, loose MonoScript, and Object arg_types.
            cab_scene_shared = make_bundle_serialized([
                (301, pc.MONO_BEHAVIOUR, monobehaviour((1, 102))),  # AudioCue in CAB-1111mono
                (302, pc.MONO_BEHAVIOUR, monobehaviour((2, 5))),    # LooseScript in globalgamemanagers.assets
            ], externals=["archive:/CAB-1111mono/CAB-1111mono", "globalgamemanagers.assets"])

            ev = struct.pack("<i", 4)
            # Cross-bundle target (CAB-2222prefab -> CAB-1111mono) with Object-mode AudioClip arg_type.
            ev += call((1, 210), "UnityEngine.MonoBehaviour, UnityEngine.CoreModule", "PlayDoorSound", mode=2,
                       arg_type="UnityEngine.AudioClip, UnityEngine.AudioModule")
            # Intra-bundle target (CAB-3333scene.sharedAssets -> CAB-1111mono) with Object-mode Sprite arg_type.
            ev += call((2, 301), "Game.Audio.AudioCue, Assembly-CSharp", "SetIcon", mode=2,
                       arg_type="UnityEngine.Sprite, UnityEngine.CoreModule")
            # Target whose MonoScript lives in loose globalgamemanagers.assets.
            ev += call((2, 302), "", "OnLooseTrigger", mode=1)
            # Legacy call (empty type) targeting cross-bundle DoorController.
            ev += call((1, 210), "", "UnlockLegacy", mode=6)
            cab_scene = make_bundle_serialized([
                (310, pc.MONO_BEHAVIOUR, monobehaviour((3, 101), ev)),
            ], externals=[
                "archive:/CAB-2222prefab/CAB-2222prefab",
                "archive:/CAB-3333scene/CAB-3333scene.sharedAssets",
                "archive:/CAB-1111mono/CAB-1111mono",
            ])
            (aa_dir / "scene_main.bundle").write_bytes(make_unityfs([
                ("CAB-3333scene", cab_scene, 4),
                ("CAB-3333scene.sharedAssets", cab_scene_shared, 4),
                ("CAB-3333scene.resS", b"\xbb" * 64, 0),
            ], block_comp=0))

            # 4. Uncompressed texture-only bundle (no class 114/115) with decoy call bytes inside Texture2D payload.
            decoy_tex = b"\0" * 32 + call((0, 0), "Fake.NeverScanned, Assembly-CSharp", "BogusMethod", mode=1)
            cab_tex = make_bundle_serialized([
                (400, 28, decoy_tex),  # Texture2D (not class 114 -> payload skipped!)
            ])
            (aa_dir / "textures_uncompressed.bundle").write_bytes(make_unityfs([
                ("CAB-4444tex", cab_tex, 4),
            ], block_comp=0))

            # 5. Extra bundle to ensure >= 4 bundles (exercises ThreadPoolExecutor path) + non-bundle sidecar ignored.
            cab_extra = make_bundle_serialized([(500, 210, b"\0" * 8)])  # SortingGroup
            (aa_dir / "extra_sorting.bundle").write_bytes(make_unityfs([
                ("CAB-5555extra", cab_extra, 4),
            ], block_comp=2))
            (aa_dir / "catalog.json").write_text("{}", encoding="utf-8")

            names, unreadable = ec.scan(d)
            self.assertEqual(unreadable, [])
            for expected in (
                "UnityEngine.AnimatorOverrideController",
                "UnityEngine.AssetBundle",
                "UnityEngine.AudioHighPassFilter",
                "UnityEngine.CompositeCollider2D",
                "UnityEngine.GameObject",
                "UnityEngine.MonoBehaviour",
                "UnityEngine.MonoScript",
                "UnityEngine.Rendering.SortingGroup",
                "UnityEngine.SpringJoint2D",
                "UnityEngine.Texture2D",
            ):
                self.assertIn(expected, names)

            targets, unresolved = pc.scan(d)
            self.assertEqual(unresolved, [])
            self.assertEqual(sorted(targets), [
                ("Assembly-CSharp", "Game.Audio.AudioCue", "SetIcon"),
                ("Assembly-CSharp", "Game.LooseScript", "OnLooseTrigger"),
                ("Assembly-CSharp", "Game.World.DoorController", "PlayDoorSound"),
                ("Assembly-CSharp", "Game.World.DoorController", "UnlockLegacy"),
                ("UnityEngine.CoreModule", "UnityEngine.MonoBehaviour", "PlayDoorSound"),
            ])
            self.assertEqual(
                targets[("Assembly-CSharp", "Game.World.DoorController", "PlayDoorSound")]["arg_types"],
                {"UnityEngine.AudioClip, UnityEngine.AudioModule"},
            )
            self.assertEqual(
                targets[("Assembly-CSharp", "Game.Audio.AudioCue", "SetIcon")]["arg_types"],
                {"UnityEngine.Sprite, UnityEngine.CoreModule"},
            )
            tsv_path = d / "persistent-calls.tsv"
            pc.write_tsv(targets, tsv_path)
            tsv_1 = tsv_path.read_text(encoding="utf-8")
            self.assertIn("UnityEngine.AudioClip, UnityEngine.AudioModule", tsv_1)
            self.assertIn("UnityEngine.Sprite, UnityEngine.CoreModule", tsv_1)
            # Re-scanning produces byte-for-byte identical deterministic TSV.
            targets2, unresolved2 = pc.scan(d)
            self.assertEqual(unresolved2, [])
            pc.write_tsv(targets2, tsv_path)
            self.assertEqual(tsv_path.read_text(encoding="utf-8"), tsv_1)

            # UI Toolkit absent before adding a UIDocument bundle, detected once one exists in StreamingAssets.
            self.assertIsNone(pc.uses_ui_toolkit(d))
            cab_ui = make_bundle_serialized([
                (600, pc.MONO_SCRIPT, monoscript("UIDocument", "UnityEngine.UIElements",
                                                 "UnityEngine.UIElementsModule.dll")),
            ])
            (aa_dir / "ui_toolkit.bundle").write_bytes(make_unityfs([("CAB-6666ui", cab_ui, 4)], block_comp=2))
            self.assertEqual(pc.uses_ui_toolkit(d), ("UnityEngine.UIElements.UIDocument", "UnityEngine.UIElementsModule"))

    def test_build_data_scan_cache_hit_and_invalidation(self):
        """build.py's data-scan cache reuses outputs when data is unchanged and invalidates when a bundle changes."""
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            game = root / "game"
            data = game / "Game_Data"
            aa = data / "StreamingAssets" / "aa"
            aa.mkdir(parents=True)
            cab1 = serialized_file([
                (10, pc.MONO_SCRIPT, monoscript("Door", "", "Assembly-CSharp.dll")),
                (11, 66, b"\0" * 8),  # CompositeCollider2D
                (12, pc.MONO_BEHAVIOUR, monobehaviour(
                    (0, 10), struct.pack("<i", 1) + call((0, 12), "Door, Assembly-CSharp", "Open"))),
            ])
            (aa / "a.bundle").write_bytes(make_unityfs([("CAB-a", cab1, 4)]))

            arch_dir = root / "arch"
            p = mock.Mock(game=game, pack=mock.Mock(data="Game_Data"), arch_dir=arch_dir)
            r1_pc = build.persistent_calls_list(p)
            r1_ec = build.engine_classes_list(p)
            self.assertEqual(r1_pc["targets"], 1)
            self.assertIn("UnityEngine.CompositeCollider2D", Path(r1_ec["path"]).read_text(encoding="utf-8"))
            self.assertIsNone(build._data_ui_toolkit_hit(p))

            # Second call with unchanged data hits the cache without invoking the scanners.
            with mock.patch.object(pc, "scan", side_effect=AssertionError("expected cache hit")), \
                 mock.patch.object(ec, "scan", side_effect=AssertionError("expected cache hit")), \
                 mock.patch.object(pc, "uses_ui_toolkit", side_effect=AssertionError("expected cache hit")):
                self.assertEqual(build.persistent_calls_list(p), r1_pc)
                self.assertEqual(build.engine_classes_list(p), r1_ec)
                self.assertIsNone(build._data_ui_toolkit_hit(p))

            # Adding a new bundle under StreamingAssets invalidates all three cached results.
            cab2 = serialized_file([
                (20, 231, b"\0" * 8),  # SpringJoint2D
                (21, pc.MONO_SCRIPT, monoscript("UIDocument", "UnityEngine.UIElements",
                                                "UnityEngine.UIElementsModule.dll")),
            ])
            (aa / "b.bundle").write_bytes(make_unityfs([("CAB-b", cab2, 4)]))
            r2_ec = build.engine_classes_list(p)
            self.assertNotEqual(r2_ec["sha256"], r1_ec["sha256"])
            self.assertIn("UnityEngine.SpringJoint2D", Path(r2_ec["path"]).read_text(encoding="utf-8"))
            self.assertEqual(build._data_ui_toolkit_hit(p),
                             ("UnityEngine.UIElements.UIDocument", "UnityEngine.UIElementsModule"))


if __name__ == "__main__":
    unittest.main()
