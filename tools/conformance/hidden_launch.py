"""From rubinite-radical (MIT, xob0t), tools/reference-capture/hidden_launch.py at 7573685; changed here: a failed
start ends the suspended player and closes the handles. conformance.py runs Unity's player on it for the probes that
need rendering ("graphics" runs).

Start a Windows program where the person using the PC can't see, hear or type into it.

The process gets its own desktop (CreateDesktop, then STARTUPINFO.lpDesktop): its windows never appear on the
user's screen and can't take focus, and the user's keyboard and mouse never reach it. It runs at BelowNormal (or
Idle) priority inside a job object that kills the whole process tree when the job closes, so a timeout, an
exception or Ctrl+C here also ends the game and its crash handler.

Windows only, standard library only.
"""

import ctypes
import ctypes.wintypes as wt
import os
import time

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
user32 = ctypes.WinDLL("user32", use_last_error=True)

BELOW_NORMAL_PRIORITY_CLASS = 0x00004000
IDLE_PRIORITY_CLASS = 0x00000040
CREATE_UNICODE_ENVIRONMENT = 0x00000400
CREATE_SUSPENDED = 0x00000004
CREATE_NO_WINDOW = 0x08000000
STARTF_USESHOWWINDOW = 0x00000001
SW_SHOWNOACTIVATE = 4
GENERIC_ALL = 0x10000000
WAIT_OBJECT_0 = 0
WAIT_TIMEOUT = 0x102
JobObjectExtendedLimitInformation = 9
JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE = 0x2000


class STARTUPINFOW(ctypes.Structure):
    _fields_ = [("cb", wt.DWORD), ("lpReserved", wt.LPWSTR), ("lpDesktop", wt.LPWSTR), ("lpTitle", wt.LPWSTR),
                ("dwX", wt.DWORD), ("dwY", wt.DWORD), ("dwXSize", wt.DWORD), ("dwYSize", wt.DWORD),
                ("dwXCountChars", wt.DWORD), ("dwYCountChars", wt.DWORD), ("dwFillAttribute", wt.DWORD),
                ("dwFlags", wt.DWORD), ("wShowWindow", wt.WORD), ("cbReserved2", wt.WORD),
                ("lpReserved2", ctypes.c_void_p), ("hStdInput", wt.HANDLE), ("hStdOutput", wt.HANDLE),
                ("hStdError", wt.HANDLE)]


class PROCESS_INFORMATION(ctypes.Structure):
    _fields_ = [("hProcess", wt.HANDLE), ("hThread", wt.HANDLE), ("dwProcessId", wt.DWORD), ("dwThreadId", wt.DWORD)]


class IO_COUNTERS(ctypes.Structure):
    _fields_ = [(n, ctypes.c_ulonglong) for n in ("ReadOperationCount", "WriteOperationCount", "OtherOperationCount",
                                                    "ReadTransferCount", "WriteTransferCount", "OtherTransferCount")]


class JOBOBJECT_BASIC_LIMIT_INFORMATION(ctypes.Structure):
    _fields_ = [("PerProcessUserTimeLimit", ctypes.c_longlong), ("PerJobUserTimeLimit", ctypes.c_longlong),
                ("LimitFlags", wt.DWORD), ("MinimumWorkingSetSize", ctypes.c_size_t),
                ("MaximumWorkingSetSize", ctypes.c_size_t), ("ActiveProcessLimit", wt.DWORD),
                ("Affinity", ctypes.c_size_t), ("PriorityClass", wt.DWORD), ("SchedulingClass", wt.DWORD)]


class JOBOBJECT_EXTENDED_LIMIT_INFORMATION(ctypes.Structure):
    _fields_ = [("BasicLimitInformation", JOBOBJECT_BASIC_LIMIT_INFORMATION), ("IoInfo", IO_COUNTERS),
                ("ProcessMemoryLimit", ctypes.c_size_t), ("JobMemoryLimit", ctypes.c_size_t),
                ("PeakProcessMemoryUsed", ctypes.c_size_t), ("PeakJobMemoryUsed", ctypes.c_size_t)]


user32.CreateDesktopW.restype = wt.HANDLE
user32.CreateDesktopW.argtypes = [wt.LPCWSTR, wt.LPCWSTR, ctypes.c_void_p, wt.DWORD, wt.DWORD, ctypes.c_void_p]
user32.CloseDesktop.argtypes = [wt.HANDLE]
kernel32.CreateJobObjectW.restype = wt.HANDLE
kernel32.CreateJobObjectW.argtypes = [ctypes.c_void_p, wt.LPCWSTR]
kernel32.SetInformationJobObject.argtypes = [wt.HANDLE, ctypes.c_int, ctypes.c_void_p, wt.DWORD]
kernel32.AssignProcessToJobObject.argtypes = [wt.HANDLE, wt.HANDLE]
kernel32.TerminateJobObject.argtypes = [wt.HANDLE, wt.UINT]
kernel32.CreateProcessW.argtypes = [wt.LPCWSTR, wt.LPWSTR, ctypes.c_void_p, ctypes.c_void_p, wt.BOOL, wt.DWORD,
                                    ctypes.c_void_p, wt.LPCWSTR, ctypes.POINTER(STARTUPINFOW),
                                    ctypes.POINTER(PROCESS_INFORMATION)]
kernel32.ResumeThread.argtypes = [wt.HANDLE]
kernel32.TerminateProcess.argtypes = [wt.HANDLE, wt.UINT]
kernel32.WaitForSingleObject.argtypes = [wt.HANDLE, wt.DWORD]
kernel32.GetExitCodeProcess.argtypes = [wt.HANDLE, ctypes.POINTER(wt.DWORD)]
kernel32.CloseHandle.argtypes = [wt.HANDLE]


def _check(ok, what):
    if not ok:
        raise ctypes.WinError(ctypes.get_last_error(), what)
    return ok


def _cmdline(argv):
    return " ".join(_quote(a) for a in argv)


def _quote(arg):
    if arg and not any(c in arg for c in ' \t"'):
        return arg
    out, slashes = ['"'], 0
    for c in arg:
        if c == "\\":
            slashes += 1
            continue
        if c == '"':
            out.append("\\" * (2 * slashes + 1) + '"')
        else:
            out.append("\\" * slashes + c)
        slashes = 0
    out.append("\\" * (2 * slashes) + '"')
    return "".join(out)


class HiddenProcess:
    """A process on its own desktop and in a kill-on-close job. Use as a context manager."""

    def __init__(self, argv, cwd, env=None, idle=False, desktop_name=None):
        self.argv, self.cwd, self.env, self.idle = list(argv), str(cwd), env, idle
        self.desktop_name = desktop_name or f"refcap-{os.getpid()}-{int(time.time())}"
        self.desktop = self.job = None
        self.pi = PROCESS_INFORMATION()

    def __enter__(self):
        # A failure here never reaches __exit__: end what was made, the suspended player first (it isn't in the job
        # yet when assigning it fails), then the handles.
        try:
            return self._start()
        except BaseException:
            if self.pi.hProcess:
                kernel32.TerminateProcess(self.pi.hProcess, 1)
            self.__exit__(None, None, None)
            raise

    def _start(self):
        self.desktop = _check(user32.CreateDesktopW(self.desktop_name, None, None, 0, GENERIC_ALL, None),
                              "CreateDesktop")
        self.job = _check(kernel32.CreateJobObjectW(None, None), "CreateJobObject")
        info = JOBOBJECT_EXTENDED_LIMIT_INFORMATION()
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        _check(kernel32.SetInformationJobObject(self.job, JobObjectExtendedLimitInformation, ctypes.byref(info),
                                                ctypes.sizeof(info)), "SetInformationJobObject")
        si = STARTUPINFOW()
        si.cb = ctypes.sizeof(si)
        si.lpDesktop = self.desktop_name
        si.dwFlags = STARTF_USESHOWWINDOW
        si.wShowWindow = SW_SHOWNOACTIVATE
        env = self.env if self.env is not None else dict(os.environ)
        block = "".join(f"{k}={v}\0" for k, v in sorted(env.items(), key=lambda kv: kv[0].upper())) + "\0"
        env_buf = ctypes.create_unicode_buffer(block, len(block))
        cmd = ctypes.create_unicode_buffer(_cmdline(self.argv))
        flags = (IDLE_PRIORITY_CLASS if self.idle else BELOW_NORMAL_PRIORITY_CLASS) | CREATE_UNICODE_ENVIRONMENT | \
            CREATE_SUSPENDED
        _check(kernel32.CreateProcessW(self.argv[0], cmd, None, None, False, flags, env_buf, self.cwd,
                                       ctypes.byref(si), ctypes.byref(self.pi)), "CreateProcess")
        # In the job before its first instruction, so nothing it starts escapes the job.
        _check(kernel32.AssignProcessToJobObject(self.job, self.pi.hProcess), "AssignProcessToJobObject")
        kernel32.ResumeThread(self.pi.hThread)
        return self

    @property
    def pid(self):
        return self.pi.dwProcessId

    def wait(self, timeout_s):
        """The exit code, or None on timeout."""
        r = kernel32.WaitForSingleObject(self.pi.hProcess, int(timeout_s * 1000))
        if r == WAIT_TIMEOUT:
            return None
        code = wt.DWORD()
        kernel32.GetExitCodeProcess(self.pi.hProcess, ctypes.byref(code))
        return code.value

    def running(self):
        return kernel32.WaitForSingleObject(self.pi.hProcess, 0) == WAIT_TIMEOUT

    def kill(self):
        if self.job:
            kernel32.TerminateJobObject(self.job, 1)

    def __exit__(self, *exc):
        self.kill()  # the whole tree, whatever state it is in
        for h in (self.pi.hThread, self.pi.hProcess, self.job):
            if h:
                kernel32.CloseHandle(h)
        if self.desktop:
            # Fails harmlessly while a thread of the (now killed) tree is still being torn down.
            for _ in range(20):
                if user32.CloseDesktop(self.desktop):
                    break
                time.sleep(0.25)
        return False
