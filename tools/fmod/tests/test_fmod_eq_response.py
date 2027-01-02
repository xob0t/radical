"""Run python -I tools/fmod/tests/test_fmod_eq_response.py -v for comparator tests.

For live parity set RADICAL_FMOD_DLL to the absolute path of a local FMOD
2.01.09 x64 DLL exporting the Core API (fmod.dll or fmodstudio.dll).
Requires Windows x64 Python and g++ on PATH. No SDK, banks or audio device.

Compare 12, 24 and 48 dB/octave slopes at 48 kHz. Allow 0.05 dB error for
FMOD gains >= -60 dB and 0.00002 absolute RMS ratio error below that floor.
"""

import ctypes as c
import math
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[3]
VERSION = 0x00020109
NOSOUND_NRT, STEREO = 4, 3
OSCILLATOR, FADER, THREE_EQ = 2, 7, 28
RATE, BLOCK = 48000, 1024
FLAT = (0, 0, 0)
CURVES = (
    # Gains in dB and crossover frequencies in Hz.
    ((0, -80, -80), 375, 3750),
    ((-80, 0, -80), 375, 3750),
    ((-80, -80, 0), 375, 3750),
    ((6, -3, -18), 500, 4500),
    ((-2, -18, 3), 325, 2600),
    ((0, -80, 0), 100, 1500),
    ((3, 3, 3), 375, 3750),
    (FLAT, 375, 3750),
)
# Integer cycles per meter block, including both isolated-band crossovers.
CASES = [(slope, gains, lo, hi, cycles * RATE / BLOCK)
         for slope in range(3) for gains, lo, hi in CURVES
         for cycles in (1, 2, 4, 8, 16, 32, 40, 80, 160, 320)]


def check_gain(reference, actual):
    """Compare RMS ratios. Below -60 dB, relative error amplifies meter noise."""
    if not all(math.isfinite(v) and v >= 0 for v in (reference, actual)):
        raise ValueError(f"Invalid RMS gain: FMOD={reference}, Radical={actual}")
    if reference >= 0.001:
        error = abs(20 * math.log10(actual / reference)) if actual else math.inf
        limit, unit = 0.05, "dB"
    else:
        error = abs(actual - reference)
        limit, unit = 0.00002, "linear"
    if error > limit:
        raise AssertionError(f"FMOD={reference:g}, Radical={actual:g}, error={error:g} > {limit:g} {unit}")
    return unit, error


class Meter(c.Structure):
    _fields_ = [("samples", c.c_int), ("peak", c.c_float * 32),
                ("rms", c.c_float * 32), ("channels", c.c_short)]


def fmod_gains(path):
    if os.name != "nt" or c.sizeof(c.c_void_p) != 8:
        raise RuntimeError("Live FMOD comparison requires Windows x64 Python")
    if not path.is_absolute() or path.drive.startswith("\\") or not path.is_file():
        raise ValueError("RADICAL_FMOD_DLL must name an existing DLL by absolute local path")
    dll = c.WinDLL(str(path))

    def call(name, *args):
        result = getattr(dll, "FMOD_" + name)(*args)
        if result:
            raise RuntimeError(f"FMOD_{name} returned {result}")

    def rms(dsp):
        meter = Meter()
        call("DSP_GetMeteringInfo", dsp, None, c.byref(meter))
        if meter.samples != BLOCK or not 1 <= meter.channels <= 32:
            raise RuntimeError(f"Invalid FMOD meter: {meter.samples} samples, {meter.channels} channels")
        return meter.rms[0]

    system, channel, sine, eq, tap = (c.c_void_p() for _ in range(5))
    call("System_Create", c.byref(system), VERSION)
    try:
        version = c.c_uint()
        call("System_GetVersion", system, c.byref(version))
        if version.value != VERSION:
            raise RuntimeError(f"Expected FMOD 2.01.09, found 0x{version.value:08x}")
        call("System_SetOutput", system, NOSOUND_NRT)
        call("System_SetSoftwareFormat", system, RATE, STEREO, 0)
        call("System_SetDSPBufferSize", system, BLOCK, 4)
        call("System_Init", system, 4, 0, None)
        for kind, handle in ((OSCILLATOR, sine), (THREE_EQ, eq), (FADER, tap)):
            call("System_CreateDSPByType", system, kind, c.byref(handle))
        call("DSP_SetParameterInt", sine, 0, 0)
        # Meter outside the EQ so its explicit bypass also has a live output.
        for dsp in (sine, tap):
            call("DSP_SetMeteringEnabled", dsp, 0, 1)
        call("System_PlayDSP", system, sine, None, 1, c.byref(channel))
        call("Channel_AddDSP", channel, 0, eq)
        call("Channel_AddDSP", channel, 0, tap)
        call("Channel_SetPaused", channel, 0)

        gains_out = []
        for slope, gains, lo, hi, hz in CASES:
            call("DSP_SetParameterFloat", sine, 1, c.c_float(hz))
            # Radical removes flat EQs. Match with a bypassed, non-flat FMOD DSP.
            settings = (-80, 0, -80) if gains == FLAT else gains
            for index, value in enumerate((*settings, lo, hi)):
                call("DSP_SetParameterFloat", eq, index, c.c_float(value))
            call("DSP_SetParameterInt", eq, 5, slope)
            call("DSP_SetBypass", eq, int(gains == FLAT))
            for _ in range(12):
                call("System_Update", system)
            source = rms(sine)
            if not 0.70 < source < 0.71:
                raise RuntimeError(f"Unexpected sine RMS at {hz} Hz: {source}")
            gains_out.append(rms(tap) / source)
        return gains_out
    finally:
        call("System_Release", system)


def radical_gains():
    work = ROOT / "work"
    work.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=work) as tmp:
        exe = Path(tmp) / "eq_response.exe"
        subprocess.run(["g++", "-std=c++17", "-O2", "-I", ROOT / "runtime",
                        Path(__file__).with_name("eq_response.cpp"), "-o", exe], check=True)
        rows = "".join(f"{s} {low} {mid} {high} {lo} {hi} {hz}\n"
                       for s, (low, mid, high), lo, hi, hz in CASES)
        result = subprocess.run([exe], input=rows, text=True, stdout=subprocess.PIPE, check=True)
        return [float(line) for line in result.stdout.splitlines()]


class EqResponseTests(unittest.TestCase):
    def test_gain_above_and_at_floor(self):
        check_gain(1, 1.005)
        for ref, actual in ((1, 1.006), (1, 0.994), (1, 0), (0.001, 0.00101)):
            with self.assertRaisesRegex(AssertionError, "dB"):
                check_gain(ref, actual)

    def test_gain_below_floor(self):
        check_gain(0, 0.00001)
        check_gain(0.00001, 0)
        with self.assertRaisesRegex(AssertionError, "linear"):
            check_gain(0.0001, 0.00013)

    def test_invalid_gain(self):
        for bad in (math.nan, math.inf, -0.01):
            with self.assertRaises(ValueError):
                check_gain(bad, 1)
            with self.assertRaises(ValueError):
                check_gain(1, bad)

    @unittest.skipUnless("RADICAL_FMOD_DLL" in os.environ, "set RADICAL_FMOD_DLL for live parity")
    def test_live_response(self):
        reference = fmod_gains(Path(os.environ["RADICAL_FMOD_DLL"]))
        actual = radical_gains()
        errors = {"dB": [], "linear": []}
        for case, ref, measured in zip(CASES, reference, actual, strict=True):
            slope, gains, lo, hi, hz = case
            with self.subTest(slope=slope, gains=gains, crossovers=(lo, hi), hz=hz):
                unit, error = check_gain(ref, measured)
                errors[unit].append(error)
        for unit, values in errors.items():
            self.assertTrue(values)
            print(f"{len(values)} points, maximum error {max(values):.6g} {unit}")


if __name__ == "__main__":
    unittest.main()
