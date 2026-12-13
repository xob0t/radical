"""Locate a usable `bash` executable, avoiding Windows WSL stubs on PATH.

On Windows (PowerShell, Task Scheduler, hourly gate batches), `shutil.which("bash")`
often resolves to a Windows Subsystem for Linux stub (`%WINDIR%\\System32\\bash.exe`,
`SysWOW64`, `Sysnative`, or `%LOCALAPPDATA%\\Microsoft\\WindowsApps\\bash.exe`) ahead
of Git for Windows. Without an installed WSL distribution, invoking that stub fails
with "Windows Subsystem for Linux has no installed distributions".

Priority on Windows (`os.name == "nt"`):
1. `shutil.which("bash")` if found and not a Windows WSL stub (preserves custom
   MSYS2/Git installs and test PATH overrides).
2. Git for Windows (`bin\\bash.exe` before `usr\\bin\\bash.exe`), looked up relative
   to `shutil.which("git")` and in standard install locations (`ProgramFiles`,
   `ProgramFiles(x86)`, `LOCALAPPDATA\\Programs`).
3. Any later non-stub `bash` on `PATH` (when a WSL stub sits earlier on `PATH`).
4. Fall back to whatever `shutil.which("bash")` originally returned, or `None`.

On POSIX (`os.name != "nt"`), returns `shutil.which("bash")` directly.
"""

import ntpath
import os
import shutil


def _norm_win(path):
    return ntpath.normpath(str(path).replace("/", "\\")).rstrip("\\").lower()


def _env_get(env, *names):
    want = {n.lower() for n in names}
    for k, v in env.items():
        if k.lower() in want and v:
            return v
    return None


def is_windows_wsl_stub(path, env=None):
    """True when `path` is a Windows WSL bash.exe stub (System32/SysWOW64/Sysnative,
    Microsoft\\WindowsApps app execution alias, or Program Files\\WSL)."""
    if not path:
        return False
    if env is None:
        env = os.environ
    norm = _norm_win(path)
    parent = ntpath.dirname(norm).rstrip("\\")

    windirs = set()
    for k, v in env.items():
        if k.lower() in ("windir", "systemroot") and v:
            windirs.add(_norm_win(v))
    if not windirs:
        windirs.add(r"c:\windows")
    for wd in windirs:
        if parent in (f"{wd}\\system32", f"{wd}\\syswow64", f"{wd}\\sysnative"):
            return True

    if parent.endswith(r"\microsoft\windowsapps"):
        return True

    prog_dirs = set()
    for k, v in env.items():
        if k.lower() in ("programfiles", "programw6432", "programfiles(x86)") and v:
            prog_dirs.add(_norm_win(v))
    if not prog_dirs:
        prog_dirs.add(r"c:\program files")
    for pd in prog_dirs:
        if parent == f"{pd}\\wsl":
            return True

    return False


def _git_bash_candidates(env):
    candidates = []
    seen = set()

    def add(p):
        key = _norm_win(p)
        if key not in seen:
            seen.add(key)
            candidates.append(p)

    # 1. Relative to `git` on PATH (e.g. <Git>\cmd\git.exe, <Git>\bin\git.exe, <Git>\mingw64\bin\git.exe).
    git = shutil.which("git")
    if git:
        git_dir = ntpath.dirname(str(git))
        for root in (ntpath.dirname(git_dir), ntpath.dirname(ntpath.dirname(git_dir))):
            if root and root != git_dir:
                add(ntpath.join(root, "bin", "bash.exe"))
                add(ntpath.join(root, "usr", "bin", "bash.exe"))

    # 2. Standard Git for Windows installation roots.
    roots = []
    for var, default in (
        ("ProgramFiles", r"C:\Program Files"),
        ("ProgramW6432", None),
        ("ProgramFiles(x86)", r"C:\Program Files (x86)"),
    ):
        base = _env_get(env, var) or default
        if base:
            roots.append(ntpath.join(base, "Git"))
    local_app = _env_get(env, "LOCALAPPDATA")
    if local_app:
        roots.append(ntpath.join(local_app, "Programs", "Git"))

    for root in roots:
        add(ntpath.join(root, "bin", "bash.exe"))
        add(ntpath.join(root, "usr", "bin", "bash.exe"))

    return candidates


def _which_non_stub_on_path(env):
    raw_path = _env_get(env, "PATH")
    if not raw_path:
        return None
    sep = ";" if os.name == "nt" else os.pathsep
    kept = []
    for entry in raw_path.split(sep):
        entry = entry.strip().strip('"')
        if not entry:
            continue
        if is_windows_wsl_stub(ntpath.join(entry, "bash.exe"), env=env):
            continue
        kept.append(entry)
    if not kept:
        return None
    try:
        cand = shutil.which("bash", path=sep.join(kept))
    except TypeError:
        return None
    if cand and not is_windows_wsl_stub(cand, env=env):
        return cand
    return None


def find_bash():
    """Return path to a usable bash executable, or None if none is found."""
    found = shutil.which("bash")
    if os.name != "nt":
        return found
    env = os.environ
    if found and not is_windows_wsl_stub(found, env=env):
        return found
    for cand in _git_bash_candidates(env):
        if os.path.isfile(cand) and not is_windows_wsl_stub(cand, env=env):
            return cand
    if found:
        other = _which_non_stub_on_path(env)
        if other:
            return other
    return found
