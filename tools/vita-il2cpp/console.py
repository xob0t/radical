"""A PS Vita over vitacompanion: its FTP server (port 1337) and command server (1338). Run it only while you hold
the console's lock (AGENTS.md, "Shared hardware"); RADICAL_VITA_HOST names the console, with no default.

    console.py install <vpk>                 stream a VPK to vitacompanion's installer
    console.py cmd "<chain>" [seconds]       run a command chain ("launch RDVM00001", "quit all", ...)
    console.py get <console path> <out>      fetch a file
    console.py put <file> <console path>     send a file
    console.py wait <console path> <out> <marker> <seconds>
                                             poll a log until it holds the marker (keeping the screen on), fetch it
    console.py ls <console dir>
    console.py rm <console path>
    console.py mkdir <console dir>
    console.py rmdir <console dir>
"""
import ftplib
import io
import os
import socket
import sys
import time

HOST = os.environ.get('RADICAL_VITA_HOST') or sys.exit('console.py: set RADICAL_VITA_HOST to the console you hold the lock for')


def ftp(timeout=30):
    c = ftplib.FTP()
    c.connect(HOST, 1337, timeout=timeout)
    c.login()
    return c


def cmd(chain, timeout=10):
    with socket.create_connection((HOST, 1338), timeout=10) as s:
        s.sendall((chain + '\n').encode())
        s.settimeout(timeout)
        out = b''
        try:
            while chunk := s.recv(4096):
                out += chunk
        except (TimeoutError, socket.timeout):
            pass
    return out.decode(errors='replace').strip()


def get_bytes(path):
    buf = io.BytesIO()
    with ftp() as c:
        c.retrbinary(f'RETR {path}', buf.write)
    return buf.getvalue()


def install(vpk):
    size = os.path.getsize(vpk)
    with socket.create_connection((HOST, 1338), timeout=30) as s, open(vpk, 'rb') as f:
        s.sendall(f'install - {size}\n'.encode())
        s.settimeout(300)
        while chunk := f.read(1 << 20):
            s.sendall(chunk)
        s.settimeout(1800)
        reply = b''
        while not reply.endswith(b'\n') and (chunk := s.recv(4096)):
            reply += chunk
    reply = reply.decode(errors='replace').strip()
    print(reply)
    return 0 if reply.startswith('Installed') else 1


def wait(path, out, marker, seconds):
    start = time.time()
    data = b''
    seen = False
    while time.time() - start < seconds:
        try:
            cmd('nosleep on; screen on', timeout=2)
        except OSError:
            pass
        try:
            data = get_bytes(path)
            seen = True
        except (ftplib.error_perm, OSError):
            data = data
        if marker.encode() in data:
            break
        time.sleep(3)
    open(out, 'wb').write(data)
    found = marker.encode() in data
    print(f'{"found" if found else "NOT found"} {marker!r} after {time.time() - start:.0f} s; {len(data)} bytes'
          f'{"" if seen else " (log never seen)"}')
    return 0 if found else 2


def main(argv):
    what = argv[0] if argv else ''
    if what == 'install':
        return install(argv[1])
    if what == 'cmd':
        print(cmd(argv[1], timeout=float(argv[2]) if len(argv) > 2 else 10))
        return 0
    if what == 'get':
        data = get_bytes(argv[1])
        open(argv[2], 'wb').write(data)
        print(len(data))
        return 0
    if what == 'wait':
        return wait(argv[1], argv[2], argv[3], float(argv[4]))
    if what == 'put':
        with ftp() as c, open(argv[1], 'rb') as f:
            c.storbinary(f'STOR {argv[2]}', f)
        return 0
    if what in ('mkdir', 'rmdir'):
        with ftp() as c:
            try:
                (c.mkd if what == 'mkdir' else c.rmd)(argv[1])
            except ftplib.error_perm as e:
                print(e)
        return 0
    if what == 'ls':
        with ftp() as c:
            c.retrlines(f'LIST {argv[1]}')
        return 0
    if what == 'rm':
        with ftp() as c:
            try:
                c.delete(argv[1])
            except ftplib.error_perm as e:
                print(e)
        return 0
    print(__doc__)
    return 1


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
