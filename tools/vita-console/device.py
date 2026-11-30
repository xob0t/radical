"""A PS Vita console over vitacompanion (FTP on port 1337, commands on 1338) and Radical's console agent
(tools/vita-console/agent, title RDCT00001): what a port's staging and run tools need on a console.

Only while you hold the console's lock (AGENTS.md, "Shared hardware"): every function here first checks that this
process runs inside rubinite-vita's `lock.py run <lock>` (RUB_LOCKS names it). The host is always given; there is no
default. Radical uses the console at 192.168.1.139 with the lock vita-device.

    python -I tools/vita-console/device.py --host <ip> df [ux0:]
    python -I tools/vita-console/device.py --host <ip> hash <console folder>     # the agent's SHA-256 of every file
    python -I tools/vita-console/device.py --host <ip> ls <console folder>

As a library (a port's tools load it by path):
    c = device.Console(host)          # checks the lock
    c.df("ux0:") -> (max bytes, free bytes, how)
    c.hash(folder) -> {relative path: (size, sha256)}, plus the folders, from the agent on the console
    c.put(file, path), c.get(path) -> bytes, c.size(path), c.mkdirs(path), c.rename(a, b), c.listing(folder),
    c.remove_tree(folder), c.install(vpk), c.cmd(chain), c.wait_file(path, marker, seconds)

The agent is installed when the one on the console isn't this build's (its eboot's size and SHA-256 are compared
over FTP: vitacompanion's FTP server can read ux0:app), then launched with a request and left to exit by itself.
"""

import ftplib
import hashlib
import io
import os
import posixpath
import secrets
import socket
import sys
import time
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
AGENT_VPK = ROOT / "work" / "vita-console" / "radical_console_agent.vpk"  # tools/vita-console/build.sh
AGENT_TITLE = "RDCT00001"
AGENT_DIR = "ux0:data/radical-console"
LOCK = "vita-device"


class Failed(Exception):
    pass


def require_lock(lock=LOCK):
    if lock not in (os.environ.get("RUB_LOCKS") or "").split(","):
        raise Failed(f"run this inside rubinite-vita's `uv run tools/downgrade/lock.py run {lock} ...` (the console's "
                     "lock, AGENTS.md \"Shared hardware\")")


class Console:
    def __init__(self, host, lock=LOCK, agent_vpk=AGENT_VPK):
        if not host:
            raise Failed("no console host given (there is no default)")
        require_lock(lock)
        self.host = host
        self.agent_vpk = Path(agent_vpk)
        self._ftp = None
        self._agent_ok = False

    # ---- vitacompanion's command server ----
    def cmd(self, chain, timeout=10):
        with socket.create_connection((self.host, 1338), timeout=10) as s:
            s.sendall((chain + "\n").encode())
            s.settimeout(timeout)
            out = b""
            try:
                while chunk := s.recv(4096):
                    out += chunk
            except (TimeoutError, socket.timeout):
                pass
        return out.decode(errors="replace").strip()

    def awake(self):
        try:
            self.cmd("nosleep on; screen on", timeout=2)
        except OSError:
            pass

    def install(self, vpk):
        size = os.path.getsize(vpk)
        with socket.create_connection((self.host, 1338), timeout=30) as s, open(vpk, "rb") as f:
            s.sendall(f"install - {size}\n".encode())
            s.settimeout(300)
            while chunk := f.read(1 << 20):
                s.sendall(chunk)
            s.settimeout(1800)
            reply = b""
            while not reply.endswith(b"\n") and (chunk := s.recv(4096)):
                reply += chunk
        reply = reply.decode(errors="replace").strip()
        if not reply.startswith("Installed"):
            raise Failed(f"installing {vpk}: {reply or 'no answer'}")
        return reply

    # ---- FTP ----
    def ftp(self):
        if self._ftp is not None:
            try:
                self._ftp.voidcmd("NOOP")
                return self._ftp
            except (ftplib.all_errors):
                self._ftp = None
        c = ftplib.FTP()
        c.connect(self.host, 1337, timeout=60)
        c.login()
        self._ftp = c
        return c

    def close(self):
        if self._ftp is not None:
            try:
                self._ftp.quit()
            except ftplib.all_errors:
                pass
            self._ftp = None

    def get(self, path):
        buf = io.BytesIO()
        self.ftp().retrbinary(f"RETR {path}", buf.write)
        return buf.getvalue()

    def get_or_none(self, path):
        try:
            return self.get(path)
        except ftplib.error_perm:
            return None

    def put(self, src, path, blocksize=1 << 18):
        with open(src, "rb") as f:
            self.ftp().storbinary(f"STOR {path}", f, blocksize=blocksize)

    def put_bytes(self, data, path):
        self.ftp().storbinary(f"STOR {path}", io.BytesIO(data))

    def size(self, path):
        """The file's size, or None if there is no such file."""
        try:
            self.ftp().voidcmd("TYPE I")
            return self.ftp().size(path)
        except ftplib.error_perm:
            return None

    def listing(self, folder):
        """[(name, is_folder, size)] of a folder, or None if it isn't one. FTPVita's LIST is ls -l style."""
        lines = []
        try:
            self.ftp().retrlines(f"LIST {folder}", lines.append)
        except ftplib.error_perm:
            return None
        out = []
        for line in lines:
            parts = line.split(None, 8)
            if len(parts) < 9:
                continue
            out.append((parts[8], parts[0].startswith("d"), int(parts[4])))
        return out

    def exists(self, path):
        parent, name = posixpath.split(path)
        entries = self.listing(parent)
        return entries is not None and any(n == name for n, _, _ in entries)

    def mkdirs(self, path):
        dev, _, rest = path.partition(":")
        cur = dev + ":"
        for part in [p for p in rest.split("/") if p]:
            cur = f"{cur}/{part}" if not cur.endswith(":") else f"{cur}{part}"
            try:
                self.ftp().mkd(cur)
            except ftplib.error_perm:
                pass

    def rename(self, a, b):
        self.ftp().rename(a, b)

    def remove(self, path):
        self.ftp().delete(path)

    def remove_tree(self, folder):
        entries = self.listing(folder)
        if entries is None:
            return
        for name, is_dir, _ in entries:
            p = f"{folder}/{name}"
            if is_dir:
                self.remove_tree(p)
            else:
                self.ftp().delete(p)
        self.ftp().rmd(folder)

    def wait_file(self, path, marker, seconds, poll=3):
        """Polls a file until it holds marker (keeping the console awake). Returns its bytes, or None at the timeout."""
        start = time.time()
        data = None
        while time.time() - start < seconds:
            self.awake()
            try:
                data = self.get(path)
            except (ftplib.error_perm, OSError, EOFError):
                self._ftp = None
            if data is not None and marker.encode() in data:
                return data
            time.sleep(poll)
        return None

    # ---- the agent ----
    def ensure_agent(self):
        if self._agent_ok:
            return
        if not self.agent_vpk.is_file():
            raise Failed(f"no {self.agent_vpk}: build it with bash tools/vita-console/build.sh")
        eboot = zipfile.ZipFile(self.agent_vpk).read("eboot.bin")
        have = self.get_or_none(f"ux0:app/{AGENT_TITLE}/eboot.bin")
        if have is None or hashlib.sha256(have).digest() != hashlib.sha256(eboot).digest():
            print(f"installing the console agent ({AGENT_TITLE}) on {self.host}", flush=True)
            self.cmd(f"quit {AGENT_TITLE}", timeout=3)
            self.install(str(self.agent_vpk))
        self._agent_ok = True

    def agent(self, lines, seconds=600, progress=None):
        """Runs the agent with a request ([command lines]) and returns its answer's lines, or raises Failed."""
        self.ensure_agent()
        token = secrets.token_hex(8)
        self.mkdirs(AGENT_DIR)
        for name in ("result.txt", "progress.txt"):
            try:
                self.remove(f"{AGENT_DIR}/{name}")
            except ftplib.error_perm:
                pass
        self.put_bytes(("\n".join([f"id {token}"] + list(lines)) + "\n").encode(), f"{AGENT_DIR}/request.txt")
        self.cmd(f"quit {AGENT_TITLE}", timeout=3)
        time.sleep(1)
        reply = self.cmd(f"launch {AGENT_TITLE}", timeout=5)
        start = time.time()
        last = None
        while time.time() - start < seconds:
            self.awake()
            data = self.get_or_none(f"{AGENT_DIR}/result.txt")
            if data is not None:
                text = data.decode("utf-8", "replace")
                out = text.splitlines()
                if out and out[0] == f"id {token}" and out[-1] == f"DONE {token}":
                    return out
                raise Failed(f"the agent's answer isn't this request's (or is cut short): {text[:200]!r}")
            if progress:
                p = self.get_or_none(f"{AGENT_DIR}/progress.txt")
                if p and p != last:
                    last = p
                    progress(int(p.strip() or 0))
            time.sleep(3)
        raise Failed(f"no answer from the agent in {seconds} s (launch: {reply!r})")

    def df(self, device="ux0:"):
        for line in self.agent([f"df {device}"], seconds=120):
            parts = line.split()
            if parts[:2] == ["df", device]:
                if parts[2] == "error":
                    raise Failed(f"the console can't say how much is free on {device}: {line}")
                return int(parts[3]), int(parts[5]), parts[7]
        raise Failed(f"no df line for {device} in the agent's answer")

    def hash(self, folder, seconds=None, progress=None):
        """{relative path: (size, sha256)} and [relative folders] for every file under folder, hashed on the console,
        and the seconds the hashing took there."""
        lines = self.agent([f"hash {folder}"], seconds=seconds or 3600, progress=progress)
        files, dirs, secs = {}, [], None
        for line in lines:
            if line.startswith("hash "):
                parts = line.split()
                if parts[2] == "error":
                    raise Failed(f"hashing {folder} on the console failed: {line}")
                secs = float(parts[-1])
            elif line.startswith("file "):
                name, size, digest = line[5:].split("\t")
                files[name] = (int(size), digest)
            elif line.startswith("dir "):
                dirs.append(line[4:])
        if secs is None:
            raise Failed(f"no hash line for {folder} in the agent's answer")
        return files, dirs, secs


def main(argv):
    import argparse
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--host", required=True)
    ap.add_argument("what", choices=("df", "hash", "ls"))
    ap.add_argument("path", nargs="?", default="ux0:")
    a = ap.parse_args(argv)
    try:
        c = Console(a.host)
        if a.what == "df":
            mx, free, how = c.df(a.path)
            print(f"{a.path} {free / 2**30:.2f} GiB free of {mx / 2**30:.2f} GiB ({how})")
        elif a.what == "ls":
            for name, is_dir, size in c.listing(a.path) or []:
                print(f"{'d' if is_dir else '-'} {size:>12} {name}")
        else:
            files, dirs, secs = c.hash(a.path, progress=lambda b: print(f"  {b / 2**20:.0f} MiB", flush=True))
            for name in sorted(files):
                print(f"{files[name][1]}  {files[name][0]:>12}  {name}")
            total = sum(s for s, _ in files.values())
            print(f"{len(files)} files, {total / 2**20:.1f} MiB in {secs:.1f} s on the console "
                  f"({total / 2**20 / max(secs, 0.001):.1f} MiB/s)")
        c.close()
    except Failed as e:
        sys.exit(str(e))


if __name__ == "__main__":
    main(sys.argv[1:])
