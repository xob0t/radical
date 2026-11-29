"""Compares two raw float32 interleaved sample files (or WAV files, decoded by ffmpeg).

    python -I tools/audio/compare.py <ours.f32> <reference> [--channels 2] [--align N]

A reference that isn't .f32 is decoded with ffmpeg (on PATH) to float32 first. Prints the frame
counts, the best alignment within +-N frames, and the maximum and RMS difference, as dB below
full scale. Exit status 0 when the signals agree to 16-bit precision (max diff < 2^-15 * 2).
Reads and writes nothing but its arguments and a temporary file beside the reference output.
"""
import argparse
import os
import subprocess
import sys
import tempfile

import numpy as np


def load(path, channels):
    if path.endswith('.f32'):
        data = np.fromfile(path, dtype='<f4')
    else:
        out = subprocess.run(['ffmpeg', '-v', 'error', '-i', path, '-f', 'f32le', '-ac', str(channels), '-'],
                             check=True, capture_output=True).stdout
        data = np.frombuffer(out, dtype='<f4')
    return data.reshape(-1, channels).astype(np.float64)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ours')
    ap.add_argument('reference')
    ap.add_argument('--channels', type=int, default=2)
    ap.add_argument('--align', type=int, default=0, help='search offsets of +-N frames')
    ap.add_argument('--tolerance', type=float, default=2.0 / 32768)
    a = ap.parse_args()
    x = load(a.ours, a.channels)
    y = load(a.reference, a.channels)
    best = None
    for off in range(-a.align, a.align + 1):
        xs = x[max(0, off):]
        ys = y[max(0, -off):]
        n = min(len(xs), len(ys))
        if n == 0:
            continue
        d = np.abs(xs[:n] - ys[:n])
        m = d.max()
        if best is None or m < best[1]:
            best = (off, m, float(np.sqrt((d ** 2).mean())), n)
    off, mx, rms, n = best
    db = lambda v: 20 * np.log10(v) if v > 0 else float('-inf')
    print(f'ours {len(x)} frames, reference {len(y)} frames; offset {off:+d}; compared {n}: '
          f'max |diff| {mx:.3g} ({db(mx):.1f} dBFS), rms {rms:.3g} ({db(rms):.1f} dBFS)')
    return 0 if mx < a.tolerance and len(x) == len(y) else 1


if __name__ == '__main__':
    sys.exit(main())
