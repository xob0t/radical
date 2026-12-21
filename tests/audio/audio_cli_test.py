"""CLI tests for radical-audio: argument validation, mono/stereo/6ch streamtest, seektest, decode, and ogg."""

import math
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

WORK = Path(__file__).resolve().parents[2] / "work" / "tests"


def align4(buf: bytearray) -> None:
    while len(buf) % 4 != 0:
        buf.append(0)


def aligned_string(buf: bytearray, s: str) -> None:
    raw = s.encode("utf-8")
    buf += struct.pack("<i", len(raw))
    buf += raw
    align4(buf)


def build_audioclip_typetree() -> bytes:
    """Embedded format-22 TypeTree blob for Unity AudioClip (class 83)."""
    strings = bytearray()
    offsets = {}

    def intern(s: str) -> int:
        if s not in offsets:
            offsets[s] = len(strings)
            strings.extend(s.encode("utf-8") + b"\0")
        return offsets[s]

    kAlign = 0x4000
    # (level, type, name, byte_size, meta_flag)
    nodes = [
        (0, "AudioClip", "Base", -1, 0),
        (1, "string", "m_Name", -1, 0),
        (2, "Array", "Array", -1, kAlign),
        (3, "int", "size", 4, 0),
        (3, "char", "data", 1, 0),
        (1, "int", "m_LoadType", 4, 0),
        (1, "int", "m_Channels", 4, 0),
        (1, "int", "m_Frequency", 4, 0),
        (1, "int", "m_BitsPerSample", 4, 0),
        (1, "float", "m_Length", 4, 0),
        (1, "bool", "m_PreloadAudioData", 1, kAlign),
        (1, "bool", "m_LoadInBackground", 1, kAlign),
        (1, "StreamedResource", "m_Resource", -1, 0),
        (2, "string", "m_Source", -1, 0),
        (3, "Array", "Array", -1, kAlign),
        (4, "int", "size", 4, 0),
        (4, "char", "data", 1, 0),
        (2, "UInt64", "m_Offset", 8, 0),
        (2, "UInt64", "m_Size", 8, 0),
        (1, "int", "m_CompressionFormat", 4, 0),
    ]
    body = bytearray()
    for idx, (lvl, ty, nm, bsz, meta) in enumerate(nodes):
        body += struct.pack("<hBBIIiiIQ", 1, lvl, 0, intern(ty), intern(nm), bsz, idx, meta, 0)
    return struct.pack("<ii", len(nodes), len(strings)) + bytes(body) + bytes(strings)


def encode_audioclip(name: str, load_type: int, channels: int, freq: int, frames: int,
                     res_source: str, offset: int, size: int) -> bytes:
    buf = bytearray()
    aligned_string(buf, name)
    buf += struct.pack("<iiiif", load_type, channels, freq, 16, frames / float(freq))
    buf += struct.pack("<B", 1)  # m_PreloadAudioData
    align4(buf)
    buf += struct.pack("<B", 0)  # m_LoadInBackground
    align4(buf)
    aligned_string(buf, res_source)
    buf += struct.pack("<QQi", offset, size, 0)
    return bytes(buf)


def build_v22_file(types_list, objs_list) -> bytes:
    """Builds a minimal valid Unity format-22 SerializedFile."""
    meta = bytearray(48)
    meta += b"6000.0.60f1\0"
    meta += struct.pack("<iB", 19, 1)  # platform=Win64, enable_type_tree=true
    meta += struct.pack("<i", len(types_list))
    for class_id, tree_blob in types_list:
        meta += struct.pack("<iBh", class_id, 0, -1)
        meta += b"\x00" * 16  # old_type_hash
        meta += tree_blob
        meta += struct.pack("<i", 0)  # dependencies count

    rel_offsets = []
    cur = 0
    for _, _, payload in objs_list:
        cur = (cur + 7) & ~7
        rel_offsets.append(cur)
        cur += len(payload)

    meta += struct.pack("<i", len(objs_list))
    for (path_id, type_index, payload), rel in zip(objs_list, rel_offsets):
        align4(meta)
        meta += struct.pack("<qQIi", path_id, rel, len(payload), type_index)

    meta += struct.pack("<iii", 0, 0, 0)  # scripts, externals, ref_types
    meta += b"synthetic\0"

    metadata_size = len(meta) - 48
    while len(meta) % 16 != 0:
        meta.append(0)
    data_offset = len(meta)
    for (_, _, payload), rel in zip(objs_list, rel_offsets):
        target = data_offset + rel
        if len(meta) < target:
            meta.extend(b"\0" * (target - len(meta)))
        meta += payload

    total_size = len(meta)
    hdr = struct.pack(">IIIIBBBB IQQQ", 0, 0, 22, 0, 0, 0, 0, 0, metadata_size, total_size, data_offset, 0)
    meta[:48] = hdr
    return bytes(meta)


def build_fsb5_pcm16(channels: int, rate_index: int, frames: int, amplitude: float = 12000.0,
                     correlated: bool = False, actual_frames: int | None = None) -> bytes:
    """Builds a single-subsound FSB5 PCM16 bank with sine waves (optionally loud/correlated or truncated)."""
    ch_index = {1: 0, 2: 1, 6: 2, 8: 3}[channels]
    pcm_frames = frames if actual_frames is None else actual_frames
    pcm = bytearray()
    for f in range(pcm_frames):
        for c in range(channels):
            freq = 440.0 if correlated else (220.0 + 110.0 * c)
            val = int(round(amplitude * math.sin(2.0 * math.pi * freq * f / 48000.0)))
            pcm += struct.pack("<h", max(-32768, min(32767, val)))
    while len(pcm) % 32 != 0:
        pcm.append(0)

    packed = ((rate_index & 0xF) << 1) | ((ch_index & 3) << 5) | ((frames & 0x3FFFFFFF) << 34)
    sh = struct.pack("<Q", packed)
    hdr = bytearray(b"FSB5")
    hdr += struct.pack("<IIIIII", 1, 1, len(sh), 0, len(pcm), 2)  # version=1, num=1, codec=PCM16(2)
    hdr.extend(b"\0" * (0x3C - len(hdr)))
    return bytes(hdr) + sh + bytes(pcm)


class AudioCliTest(unittest.TestCase):
    def run_cli(self, *args):
        r = subprocess.run([str(EXE), *args], capture_output=True, text=True, timeout=60)
        return r.returncode, r.stdout, r.stderr

    def make_fixture(self) -> Path:
        tmp = tempfile.TemporaryDirectory(prefix="audio-cli-", dir=WORK)
        self.addCleanup(tmp.cleanup)
        data = Path(tmp.name)

        res_bytes = bytearray()
        clips = []
        specs = (
            ("MonoTone", 1, 12000.0, False, None),
            ("StereoTone", 2, 12000.0, False, None),
            ("SurroundTone", 6, 12000.0, False, None),
            # Loud correlated 6ch (0.73 per channel -> ~1.77 stereo downmix peak) exercises Mixer's output peak limiter.
            ("LoudSurround", 6, 24000.0, True, None),
            # Truncated bank declaring 4096 frames with only 256 frames of PCM payload.
            ("TruncatedMono", 1, 12000.0, False, 256),
            # Near-tail truncation: 4096 declared frames with 4000 actual (all seek points lie inside prefix).
            ("NearTailTruncMono", 1, 12000.0, False, 4000),
        )
        for idx, (name, ch, amp, corr, actual) in enumerate(specs, start=1):
            bank = build_fsb5_pcm16(ch, rate_index=9, frames=4096, amplitude=amp, correlated=corr,
                                    actual_frames=actual)  # 48000 Hz
            off = len(res_bytes)
            res_bytes += bank
            payload = encode_audioclip(name, load_type=2, channels=ch, freq=48000, frames=4096,
                                       res_source="test.resource", offset=off, size=len(bank))
            clips.append((idx, 0, payload))

        (data / "test.resource").write_bytes(bytes(res_bytes))
        (data / "globalgamemanagers").write_bytes(build_v22_file([], []))
        (data / "resources.assets").write_bytes(build_v22_file([(83, build_audioclip_typetree())], clips))
        return data

    def test_missing_option_value_exits_2(self):
        for opt in ("--schemas", "--clip", "--out", "--from", "--load-type"):
            with self.subTest(opt=opt):
                rc, _, err = self.run_cli("list", "dummy", opt)
                self.assertEqual(rc, 2, err)
                self.assertIn("requires a value", err)

    def test_decode_and_ogg_require_out(self):
        for cmd in ("decode", "ogg"):
            with self.subTest(cmd=cmd):
                rc, _, err = self.run_cli(cmd, "dummy", "--clip", "MonoTone")
                self.assertEqual(rc, 2, err)
                self.assertIn("--out", err)
                rc2, _, err2 = self.run_cli(cmd, "dummy", "--clip", "MonoTone", "--out", "")
                self.assertEqual(rc2, 2, err2)
                self.assertIn("--out", err2)

    def test_unknown_command_exits_2(self):
        rc, _, err = self.run_cli("notacommand", "dummy")
        self.assertEqual(rc, 2, err)
        self.assertIn("unknown command", err)

    def test_mono_stereo_surround_streamtest_and_seektest(self):
        data = self.make_fixture()
        rc, out, err = self.run_cli("list", str(data))
        self.assertEqual(rc, 0, err)
        for name in ("MonoTone", "StereoTone", "SurroundTone", "LoudSurround"):
            self.assertIn(name, out)

        for name in ("MonoTone", "StereoTone", "SurroundTone", "LoudSurround"):
            with self.subTest(clip=name):
                rc, out, err = self.run_cli("streamtest", str(data), "--clip", name)
                self.assertEqual(rc, 0, out + err)
                self.assertIn("0 underruns, max |mix - decode| 0", out)

        rc, out, err = self.run_cli("seektest", str(data), "--clip", "MonoTone")
        self.assertEqual(rc, 0, out + err)
        self.assertIn("0 differ from the full decode", out)

        for trunc_name, actual in (("TruncatedMono", 256), ("NearTailTruncMono", 4000)):
            with self.subTest(truncated=trunc_name):
                rc_trunc, out_trunc, err_trunc = self.run_cli("seektest", str(data), "--clip", trunc_name)
                self.assertEqual(rc_trunc, 1, out_trunc + err_trunc)
                self.assertIn(f"full decode returned {actual} frames", err_trunc)

        out_f32 = data / "mono.f32"
        rc, out, err = self.run_cli("decode", str(data), "--clip", "MonoTone", "--out", str(out_f32))
        self.assertEqual(rc, 0, out + err)
        self.assertEqual(out_f32.stat().st_size, 4096 * 4)

        out_ogg = data / "mono.ogg"
        rc, out, err = self.run_cli("ogg", str(data), "--clip", "MonoTone", "--out", str(out_ogg))
        self.assertEqual(rc, 1, out + err)
        self.assertIn("not Vorbis", err)
        self.assertFalse(out_ogg.exists())


if __name__ == "__main__":
    if len(sys.argv) < 2 or not Path(sys.argv[1]).is_file():
        sys.exit("usage: audio_cli_test.py <path to built radical-audio> [unittest options]")
    EXE = Path(sys.argv.pop(1)).resolve()
    WORK.mkdir(parents=True, exist_ok=True)
    unittest.main()
