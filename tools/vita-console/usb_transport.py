"""USB CDC ACM serial transport for vitacompanion (upstream 1.13+ `usb on` / `usb auto`).

Adapted from devnoname120/vitacompanion's tools/vcusb.py (MIT license). No third-party dependencies beyond Python 3.8.
"""

import glob
import itertools
import os
import struct
import time

BLOCK = 512
CHUNK = 64 * 1024
PIECE = 10 * BLOCK
REQUEST = struct.Struct("<4sIIIQQ480s")
ACK = b"VCA1".ljust(BLOCK, b"\0")
REPLY = struct.Struct("<4sIiIQQ")
PING, COMMAND, GET, PUT, LIST, STAT, MKDIR, DELETE, RENAME = range(9)

SCE_ENOENT = 0x80010002
SCE_EEXIST = 0x80010011


class UsbError(OSError):
    """Transport or console-side error over vitacompanion's USB CDC serial protocol."""

    def __init__(self, message, code=None):
        super().__init__(message)
        self.code = code


class WindowsPort:
    def __init__(self, name):
        import ctypes
        from ctypes import wintypes

        self.ct, self.wt = ctypes, wintypes
        k = self.k = ctypes.WinDLL("kernel32", use_last_error=True)
        k.CreateFileW.restype = wintypes.HANDLE
        k.CreateFileW.argtypes = [
            wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
            wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE,
        ]
        for f in (k.ReadFile, k.WriteFile):
            f.argtypes = [
                wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD,
                ctypes.POINTER(wintypes.DWORD), ctypes.c_void_p,
            ]
        k.SetCommTimeouts.argtypes = [wintypes.HANDLE, ctypes.c_void_p]
        k.SetupComm.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.DWORD]
        k.PurgeComm.argtypes = [wintypes.HANDLE, wintypes.DWORD]
        k.CloseHandle.argtypes = [wintypes.HANDLE]
        self.h = k.CreateFileW("\\\\.\\" + name, 0xC0000000, 0, None, 3, 0, None)
        if self.h in (None, wintypes.HANDLE(-1).value):
            raise UsbError(f"cannot open {name}: {ctypes.WinError(ctypes.get_last_error())}")
        k.SetupComm(self.h, 1 << 18, 1 << 18)
        # Reads return as soon as some data is there, or after one second.
        timeouts = (wintypes.DWORD * 5)(0xFFFFFFFF, 0xFFFFFFFF, 1000, 0, 20000)
        k.SetCommTimeouts(self.h, timeouts)
        self.flush()

    def flush(self):
        self.k.PurgeComm(self.h, 0xF)

    def read(self, size):
        buffer = self.ct.create_string_buffer(size)
        got = self.wt.DWORD()
        if not self.k.ReadFile(self.h, buffer, size, self.ct.byref(got), None):
            raise UsbError(f"read: {self.ct.WinError(self.ct.get_last_error())}")
        return buffer.raw[:got.value]

    def write(self, data):
        while data:
            sent = self.wt.DWORD()
            if not self.k.WriteFile(self.h, bytes(data), len(data), self.ct.byref(sent), None):
                raise UsbError(f"write: {self.ct.WinError(self.ct.get_last_error())}")
            if sent.value == 0:
                raise UsbError("write timed out")
            data = data[sent.value:]

    def close(self):
        self.k.CloseHandle(self.h)

    @staticmethod
    def find():
        import winreg

        found = []
        for device in ("PID_1337&MI_04", "PID_1338"):
            found += WindowsPort.port_names(r"SYSTEM\CurrentControlSet\Enum\USB\VID_054C&" + device)
        present = set()
        try:
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DEVICEMAP\SERIALCOMM") as key:
                for i in itertools.count():
                    try:
                        present.add(winreg.EnumValue(key, i)[1])
                    except OSError:
                        break
        except OSError:
            pass
        return [p for p in found if p in present]

    @staticmethod
    def port_names(base):
        import winreg

        found = []
        try:
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, base) as key:
                for i in itertools.count():
                    try:
                        name = winreg.EnumKey(key, i)
                    except OSError:
                        break
                    try:
                        with winreg.OpenKey(key, name + r"\Device Parameters") as p:
                            found.append(winreg.QueryValueEx(p, "PortName")[0])
                    except OSError:
                        pass
        except OSError:
            pass
        return found


class UnixPort:
    def __init__(self, name):
        import termios
        import tty

        self.fd = os.open(name, os.O_RDWR | os.O_NOCTTY)
        tty.setraw(self.fd)
        termios.tcflush(self.fd, termios.TCIOFLUSH)

    def flush(self):
        import termios

        termios.tcflush(self.fd, termios.TCIOFLUSH)

    def read(self, size):
        import select

        if not select.select([self.fd], [], [], 1)[0]:
            return b""
        return os.read(self.fd, size)

    def write(self, data):
        while data:
            data = data[os.write(self.fd, data):]

    def close(self):
        os.close(self.fd)

    @staticmethod
    def find():
        return (
            glob.glob("/dev/serial/by-id/*VitaCompanion*")
            or glob.glob("/dev/serial/by-id/*vitastream*")
            or glob.glob("/dev/cu.usbmodem*VCOMPUSB*")
            or glob.glob("/dev/cu.usbmodem*vitastream*")
        )


class Vita:
    def __init__(self, port=None):
        kind = WindowsPort if os.name == "nt" else UnixPort
        port = None if port in (None, "", "auto") else port
        port = port or os.environ.get("VCUSB_PORT")
        ports = [port] if port else kind.find()
        if not ports:
            raise UsbError("Vita not found on USB")
        for i, candidate in enumerate(ports):
            try:
                self._open(kind, candidate, 8 if i == len(ports) - 1 else 2)
                return
            except UsbError:
                if i == len(ports) - 1:
                    raise

    def _open(self, kind, port, attempts):
        self.name = port
        self.port = kind(port)
        self.sequence = int(time.time() * 1000) & 0xFFFFFF
        self.buffer = b""
        for attempt in range(attempts):
            try:
                self.request(PING, timeout=1.5)
                return
            except UsbError:
                if attempt == attempts - 1:
                    self.port.close()
                    raise

    def close(self):
        self.port.close()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def _read(self, size, timeout):
        end = time.monotonic() + timeout
        parts, have = [self.buffer[:size]], len(self.buffer[:size])
        self.buffer = self.buffer[size:]
        while have < size:
            data = self.port.read(min(size - have, 1 << 18))
            if data:
                parts.append(data)
                have += len(data)
                end = time.monotonic() + timeout
            elif time.monotonic() > end:
                raise UsbError("no answer from the Vita")
        return b"".join(parts)

    def reply(self, timeout):
        """Waits for the reply to the last request, skipping stale data."""
        end = time.monotonic() + timeout
        data = b""
        while True:
            if len(data) < REPLY.size:
                data += self._read(REPLY.size - len(data), max(end - time.monotonic(), 0.1))
            magic, sequence, result, _, size, _ = REPLY.unpack(data)
            if magic == b"VCR1" and sequence == self.sequence:
                if result < 0:
                    code = result & 0xFFFFFFFF
                    if code == SCE_ENOENT:
                        raise FileNotFoundError(f"Vita USB: not found (0x{code:08X})")
                    raise UsbError(f"error 0x{code:08X}", code=code)
                return result, size
            data = data[1:]
            if time.monotonic() > end:
                raise UsbError("no answer from the Vita")

    def request(self, op, text=b"", size=0, offset=0, timeout=20):
        if isinstance(text, str):
            text = text.encode("utf-8")
        if len(text) >= 480:
            raise UsbError("text too long")
        self.sequence = (self.sequence + 1) & 0xFFFFFFFF
        self.port.write(REQUEST.pack(b"VCU1", self.sequence, op, 0, size, offset, text))
        return self.reply(timeout)

    def stream(self, size, timeout=20):
        left = size
        while left:
            data = self._read(min(left, PIECE), timeout)
            self.port.write(ACK)
            left -= len(data)
            yield data
        if size and size % BLOCK == 0:
            self._read(1, 5)

    def data(self, op, text, timeout=60):
        _, size = self.request(op, text, timeout=timeout)
        return b"".join(self.stream(size, timeout=max(20, timeout)))

    def command(self, text, timeout=60):
        return self.data(COMMAND, text, timeout=timeout).decode("utf-8", "replace")

    def listing(self, path):
        try:
            raw = self.data(LIST, path).decode("utf-8", "replace")
        except FileNotFoundError:
            return None
        out = []
        for line in raw.splitlines():
            parts = line.split("\t", 2)
            if len(parts) < 3 or parts[2] in (".", ".."):
                continue
            out.append((parts[2], parts[0] == "d", int(parts[1])))
        return out

    def stat(self, path):
        try:
            res, size = self.request(STAT, path)
        except FileNotFoundError:
            return None
        return (res == 1, size)

    def get_bytes(self, path):
        _, size = self.request(GET, path, timeout=60)
        return b"".join(self.stream(size))

    def put_file(self, local, path):
        size = os.path.getsize(local)
        with open(local, "rb") as f:
            self.request(PUT, path, size=size)
            left = size
            while left:
                chunk = f.read(min(left, CHUNK))
                if not chunk:
                    raise UsbError("file changed while sending")
                left -= len(chunk)
                self.port.write(chunk + bytes(-len(chunk) % BLOCK))
        self.reply(60)
        return size

    def put_bytes(self, data, path):
        size = len(data)
        self.request(PUT, path, size=size)
        offset = 0
        while offset < size:
            chunk = data[offset:offset + CHUNK]
            offset += len(chunk)
            self.port.write(chunk + bytes(-len(chunk) % BLOCK))
        self.reply(60)
        return size

    def mkdir(self, path):
        try:
            self.request(MKDIR, path)
        except UsbError as e:
            if e.code != SCE_EEXIST:
                raise

    def delete(self, path):
        self.request(DELETE, path)

    def rename(self, old, new):
        self.request(RENAME, old.encode("utf-8") + b"\0" + new.encode("utf-8"))
