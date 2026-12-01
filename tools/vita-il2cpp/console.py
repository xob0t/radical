"""A thin CLI over tools/vita-console/device.py (vitacompanion FTP on 1337, commands on 1338).

The host is given with --host (no default) and enforced through device.Console: only consoles in device.DEVICES are
allowed (192.168.1.151 and any other address are refused before connecting), and the live lock receipt from
rubinite-vita's `lock.py run vita-device` is checked before every connection and FTP call.

    console.py --host <ip> check                          verify host and live lock receipt without connecting
    console.py --host <ip> install <vpk>                  stream a VPK to vitacompanion's installer
    console.py --host <ip> cmd "<chain>" [seconds]        run a command chain ("launch RDVM00001", "quit all", ...)
    console.py --host <ip> get <console path> <out>       fetch a file
    console.py --host <ip> put <file> <console path>      send a file
    console.py --host <ip> wait <console path> <out> <marker> <seconds>
                                                          poll a log until it holds the marker, fetch it
    console.py --host <ip> ls <console dir>
    console.py --host <ip> rm <console path>
    console.py --host <ip> mkdir <console dir>
    console.py --host <ip> rmdir <console dir>
"""

import argparse
import ftplib
import sys
import time
from pathlib import Path

CONSOLE_DIR = Path(__file__).resolve().parents[1] / "vita-console"
if str(CONSOLE_DIR) not in sys.path:
    sys.path.insert(0, str(CONSOLE_DIR))
import device  # noqa: E402


def _wait(c, path, out, marker, seconds):
    start = time.time()
    data = c.wait_file(path, marker, seconds)
    found = data is not None
    if not found:
        try:
            data = c.get_or_none(path)
        except device.LOST:
            data = None
    seen = data is not None
    Path(out).write_bytes(data or b"")
    print(f'{"found" if found else "NOT found"} {marker!r} after {time.time() - start:.0f} s; '
          f'{len(data or b"")} bytes{"" if seen else " (log never seen)"}')
    return 0 if found else 2


def _parser():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0], allow_abbrev=False)
    ap.add_argument("--host", required=True, help="the console's address (no default)")
    sub = ap.add_subparsers(dest="what", required=True)
    sub.add_parser("check")
    p = sub.add_parser("install")
    p.add_argument("vpk")
    p = sub.add_parser("cmd")
    p.add_argument("chain")
    p.add_argument("seconds", nargs="?", type=float, default=10.0)
    p = sub.add_parser("get")
    p.add_argument("path")
    p.add_argument("out")
    p = sub.add_parser("put")
    p.add_argument("file")
    p.add_argument("path")
    p = sub.add_parser("wait")
    p.add_argument("path")
    p.add_argument("out")
    p.add_argument("marker")
    p.add_argument("seconds", type=float)
    for name in ("ls", "rm", "mkdir", "rmdir"):
        p = sub.add_parser(name)
        p.add_argument("path")
    return ap


def main(argv=None, env=None, alive=None):
    a = _parser().parse_args(argv)
    c = None
    try:
        c = device.Console(a.host, env=env, alive=alive)
        if a.what == "check":
            return 0
        if a.what == "install":
            print(c.install(a.vpk))
            return 0
        if a.what == "cmd":
            print(c.cmd(a.chain, timeout=a.seconds))
            return 0
        if a.what == "get":
            data = c.get(a.path)
            Path(a.out).write_bytes(data)
            print(len(data))
            return 0
        if a.what == "put":
            c.put(a.file, a.path)
            return 0
        if a.what == "wait":
            return _wait(c, a.path, a.out, a.marker, a.seconds)
        if a.what == "ls":
            entries = c.listing(a.path)
            if entries is None:
                print(f"{a.path}: not found", file=sys.stderr)
                return 1
            for name, is_dir, size in entries:
                print(f"{'d' if is_dir else '-'} {size:>12} {name}")
            return 0
        if a.what == "mkdir":
            c.mkdirs(a.path)
            return 0
        if a.what == "rmdir":
            try:
                c.rmdir(a.path)
            except ftplib.error_perm as e:
                print(e)
            return 0
        if a.what == "rm":
            try:
                c.remove(a.path)
            except ftplib.error_perm as e:
                print(e)
            return 0
    except device.Failed as e:
        print(e, file=sys.stderr)
        return 1
    finally:
        if c is not None:
            c.close()
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
