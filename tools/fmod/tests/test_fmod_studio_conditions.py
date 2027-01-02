"""Optional Studio 2.01.09 transition comparison, Windows x64 with csc or mcs.

Set RADICAL_FMOD_DLL to the absolute path of a trusted x64 fmodstudio.dll.
An unset variable or Core-only fmod.dll skips the comparison. Other setup errors fail.
Run python -I -m unittest discover -s tools/fmod/tests -p test_fmod_studio_conditions.py -v
The fixture has one silent event, no instruments, sound data, strings bank or external files.
"""

import ctypes as c
import os
from pathlib import Path
import struct
import unittest

from test_fmod_bank import _arr, _chunk, _guid, _list, _packed, _str_packed, fb, fr
from test_fmod_conditions import _cases, _export, probe_conditions


VERSION = 0x00020109
FEV_VERSION = 0x87
PLAYING, STOPPING = 0, 4
UNLIMITED = 0x7FFFFFFF
NAMES = ("First", "Second")


def _group(tag, items):
    count = [_chunk(b"LCNT", struct.pack("<I", len(items)))] if items else []
    return _list(tag, count + items)


def _bus(kind, index, parent, public):
    head = _guid(index) + _packed(24) + _guid(parent) + struct.pack("<Ii", 3, -1)
    # Stereo, empty pre/post effects, unity gain, no VCAs, unlimited instances.
    body = (struct.pack("<BI", public, 3) + _packed(1) * 2 + _packed(8) + struct.pack("<ff", 0, 0)
            + _packed(1) + struct.pack("<iiHHi", UNLIMITED, 0 if kind == b"I" else 2, 1, 1, -1))
    return _list(kind + b"BUS", [_chunk(kind + b"BSB", head), _chunk(b"BUS ", body), _list(b"PRPS", [])])


def _bank(condition, discrete):
    # A 200 ms point transition jumps to 500 ms. The last marker keeps both paths alive.
    markers = [_guid(i) + struct.pack("<I", t) + _str_packed(name) + struct.pack("<I", 0)
               for i, t, name in ((61, 24000, "Target"), (62, 48000, "End"))]
    timeline = _guid(51) + _arr([]) * 3 + _arr(markers) + _arr([])
    transition = (_guid(70) + _guid(61) + struct.pack("<III", 9600, 9600, len(condition))
                  + condition + struct.pack("<IIfI", 0, 0, 100, 0))
    jump = _list(b"TRAN", [_chunk(b"TRNB", transition), _chunk(b"TRTL", b"")])
    ruler = _list(b"TMLN", [_chunk(b"TLNB", timeline), _group(b"TRNS", [jump]), _chunk(b"CTRO", _arr([]))])

    # 0x10 in the second event flag word enables the stop predicate during ALLOWFADEOUT.
    event = (_guid(50) + _guid(0) + _guid(51) + _guid(11) + _guid(12)
             + struct.pack("<iIBI", UNLIMITED, 128, 0, 0) + _arr([_guid(91), _guid(92)])
             + struct.pack("<IIIfI", 0, 0, 2, 0, 0x51) + _arr([_guid(14)])
             + _arr([struct.pack("<Q", n) for n in (1, 2)]) + _arr([]))
    groups = {
        b"MBSS": [_bus(b"M", 10, 0, True), _bus(b"M", 12, 0, False)],
        b"IBSS": [_bus(b"I", 11, 13, True)],
        b"GBSS": [_bus(b"G", 13, 10, True), _bus(b"G", 14, 12, False)],
        b"TLNS": [ruler],
        b"EVTS": [_list(b"EVNT", [_chunk(b"EVTB", event), _list(b"PRPS", [])])],
        b"PRMS": [], b"PMLS": [],
    }
    for i, name in enumerate(NAMES, 1):
        parameter = (_guid(i) + struct.pack("<II", 8 if discrete else 0, 0)
                     + _str_packed(name) + struct.pack("<6f", -3, 3, 0, 0, 0, 0))
        layout = _guid(90 + i) + _guid(i) + _arr([]) + struct.pack("<I", 0)
        groups[b"PRMS"].append(_list(b"PARM", [_chunk(b"PRMB", parameter), _list(b"PRPS", [])]))
        groups[b"PMLS"].append(_list(b"PMLO", [_chunk(b"PMLB", layout), _chunk(b"CTRO", _arr([]))]))

    # The Studio reader requires the empty sections in format order.
    sections = (b"IBSS GBSS RBSS MBSS BEFX PEFX SEFX SCFX VCAS EVTS TLNS PMLS PRMS CTRS CRVS "
                b"MPGS MUIS SPIS PRIS EVIS WAIS EFIS CMDS SLNS LWVS WAVS SNAS MODS").split()
    project = [_chunk(b"BNKI", _guid(90) + struct.pack("<IIII", 0, 0, 1, 7))]
    project.extend(_group(tag, groups.get(tag, [])) for tag in sections)
    for tag in (b"SNDH", b"STDT", b"STBL", b"HASH", b"DEL ", b"MUTE", b"REFI", b"PLAT"):
        project.append(_chunk(tag, _packed(0) if tag == b"HASH" else b""))
    fmt = _chunk(b"FMT ", struct.pack("<II", FEV_VERSION, 0x84))
    return _chunk(b"RIFF", b"FEV " + fmt + _list(b"PROJ", project))


class _Parameter(c.Structure):
    # FMOD_STUDIO_PARAMETER_DESCRIPTION before the GUID field added in later ABIs.
    _fields_ = [("name", c.c_char_p), ("id", c.c_uint * 2), ("minimum", c.c_float), ("maximum", c.c_float),
                ("default", c.c_float), ("type", c.c_int), ("flags", c.c_uint)]


def _observe(dll, raw, values, discrete, stopping):
    def call(name, *args):
        code = getattr(dll, "FMOD_" + name)(*args)
        if code:
            raise RuntimeError(f"{name}: FMOD_RESULT={code}")

    def get(name, *args, kind=c.c_int):
        result = kind()
        call(name, *args, c.byref(result))
        return result if kind == c.c_void_p else result.value

    studio = c.c_void_p()
    call("Studio_System_Create", c.byref(studio), VERSION)
    try:
        core = get("Studio_System_GetCoreSystem", studio, kind=c.c_void_p)
        if get("System_GetVersion", core) != VERSION:
            raise RuntimeError("FMOD 2.01.09 required")
        call("System_SetOutput", core, 4)  # NOSOUND_NRT
        call("System_SetSoftwareFormat", core, 48000, 3, 0)
        call("System_SetDSPBufferSize", core, 480, 4)
        call("Studio_System_Initialize", studio, 32, 4 | 16, 1 | 2, None)
        if get("System_GetOutput", core) != 4:
            raise AssertionError("Expected NOSOUND_NRT output")
        data = _bank(raw, discrete)
        bank = get("Studio_System_LoadBankMemory", studio, data, len(data), 0, 0, kind=c.c_void_p)
        desc = get("Studio_System_GetEventByID", studio, _guid(50), kind=c.c_void_p)
        if (get("Studio_Bank_GetEventCount", bank) != 1 or get("Studio_EventDescription_GetLength", desc) != 1000
                or get("Studio_EventDescription_GetParameterDescriptionCount", desc) != 2):
            raise AssertionError("Unexpected synthetic event metadata")
        inst = get("Studio_EventDescription_CreateInstance", desc, kind=c.c_void_p)
        for name, value in zip(NAMES, values, strict=True):
            info = _Parameter()
            call("Studio_EventDescription_GetParameterDescriptionByName", desc, name.encode(), c.byref(info))
            if bool(info.flags & 8) != discrete or (info.minimum, info.maximum) != (-3, 3):
                raise AssertionError(f"Unexpected parameter description for {name}")
            call("Studio_EventInstance_SetParameterByName", inst, name.encode(), c.c_float(value), 1)
        call("Studio_EventInstance_Start", inst)

        # Synchronous updates advance one 480-sample block (10 ms) each.
        for step in range(21):
            if stopping and step == 10:
                call("Studio_EventInstance_Stop", inst, 0)  # ALLOWFADEOUT
            call("Studio_System_Update", studio)
            if step in (9, 19, 20):
                state = get("Studio_EventInstance_GetPlaybackState", inst)
                pos = get("Studio_EventInstance_GetTimelinePosition", inst)
                expected = STOPPING if stopping and step >= 10 else PLAYING
                if state != expected or (step < 20 and pos != step * 10):
                    raise AssertionError(f"Unexpected transport at {step=}: {state=}, {pos=}")
        for name, value in zip(NAMES, values, strict=True):
            current, final = c.c_float(), c.c_float()
            call("Studio_EventInstance_GetParameterByName", inst, name.encode(), c.byref(current), c.byref(final))
            if current.value != value or final.value != value:
                raise AssertionError(f"Parameter {name} did not settle at {value}")
        if pos not in (200, 500):
            raise AssertionError(f"Unexpected transition position {pos}")
        call("Studio_EventInstance_Release", inst)
        return pos == 500
    finally:
        call("Studio_System_Release", studio)


class StudioConditions(unittest.TestCase):
    @unittest.skipUnless("RADICAL_FMOD_DLL" in os.environ, "set RADICAL_FMOD_DLL for live Studio comparison")
    def test_live_conditions(self):
        path = Path(os.environ["RADICAL_FMOD_DLL"])
        if os.name != "nt" or c.sizeof(c.c_void_p) != 8:
            self.fail("Windows x64 Python required")
        if not path.is_absolute() or path.drive.startswith("\\\\") or not path.is_file():
            self.fail("RADICAL_FMOD_DLL must be an absolute local file path")
        if path.name.lower() == "fmod.dll":
            self.skipTest("Use fmodstudio.dll for the Studio API")
        dll = c.WinDLL(str(path))
        builder = fr.Builder(fb.Project([], {}, {kind: {} for kind in fb.KINDS}))
        cases = list(_cases())
        self.assertEqual({case[-1] for case in cases}, {False, True})
        rows = ((stop, _export(builder, raw, values, discrete, FEV_VERSION))
                for raw, values, discrete, stop, _ in cases)
        try:
            answers = probe_conditions(rows)
        except unittest.SkipTest as exc:
            self.fail(str(exc))
        self.assertFalse(builder.notes)
        for (raw, values, discrete, stop, expected), actual in zip(cases, answers, strict=True):
            with self.subTest(condition=raw.hex(), values=values, discrete=discrete, stopping=stop):
                jumped = _observe(dll, raw, values, discrete, stop)
                self.assertEqual(jumped, expected)
                self.assertEqual(actual, (jumped, jumped))
