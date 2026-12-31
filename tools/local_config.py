"""The local configuration: the machines, consoles and lock files of one PC, kept out of every repository.

Radical's tools and its game ports' tools read the same file (docs/local-config.md has the schema):

  RADICAL_LOCAL_CONFIG, if set; else %LOCALAPPDATA%\\radical\\local.json on Windows, or
  ${XDG_CONFIG_HOME:-~/.config}/radical/local.json elsewhere.

It lives outside the checkout, so every worktree of every repo sees the same file. A missing file is an empty
configuration: whatever needs a value from it refuses, naming the key. Paths in it may use %VAR%, $VAR and ~.

    python -I tools/local_config.py path                  # where the file is looked for
    python -I tools/local_config.py get <key.key...>      # a value (exit 3, with a message, when it isn't set)

vita_host.ssh and vita_host.root give way to RADICAL_VITA_HOST and RADICAL_VITA_ROOT, here and in vita_ssh() and
vita_root(). psp2cgc gives way to RADICAL_PSP2CGC in psp2cgc(). As a library (a port's tools load it by path):
load(), get(key), require(key), vita_ssh(), vita_root(), psp2cgc(), expand(path). Standard library only.
"""

import json
import os
import re
import sys
from pathlib import Path

ENV = "RADICAL_LOCAL_CONFIG"
DOC = "docs/local-config.md"


class Missing(Exception):
    pass


def path(env=None):
    env = os.environ if env is None else env
    if env.get(ENV):
        return Path(env[ENV])
    if os.name == "nt":
        local = env.get("LOCALAPPDATA")
        return (Path(local) if local else Path.home() / "AppData" / "Local") / "radical" / "local.json"
    xdg = env.get("XDG_CONFIG_HOME")
    return (Path(xdg) if xdg else Path.home() / ".config") / "radical" / "local.json"


def load(env=None):
    """The configuration as a dict ({} when there is no file). A file that isn't a JSON object is an error."""
    p = path(env)
    try:
        text = p.read_text(encoding="utf-8-sig")
    except FileNotFoundError:
        return {}
    except OSError as e:  # a folder, a file that can't be read
        raise Missing(f"the local config {p} can't be read ({e.strerror or e}); it must be a JSON file ({DOC})") from None
    try:
        data = json.loads(text)
    except ValueError as e:
        raise Missing(f"{p} isn't valid JSON: {e}") from None
    if not isinstance(data, dict):
        raise Missing(f"{p} must hold a JSON object ({DOC})")
    return data


def get(key, default=None, env=None, config=None):
    """A dotted key's value ("vita_host.ssh"), or default when any part of it is absent."""
    node = load(env) if config is None else config
    for part in key.split("."):
        if not isinstance(node, dict) or part not in node:
            return default
        node = node[part]
    return node


def require(key, env=None, config=None, why=""):
    value = get(key, env=env, config=config)
    if value in (None, "", {}, []):
        raise Missing(f"{key} isn't set in the local config ({path(env)}; schema in {DOC})"
                      + (f": {why}" if why else ""))
    return value


def vita_ssh(env=None, config=None):
    """The Vita host's ssh destination (builds in vitasdk/vitasdk, runs Vita3K): RADICAL_VITA_HOST, else
    vita_host.ssh."""
    env = os.environ if env is None else env
    return env.get("RADICAL_VITA_HOST") or require("vita_host.ssh", env, config, "the Vita build and Vita3K host")


def vita_root(env=None, config=None):
    """The Vita host's working folder (absolute, POSIX): RADICAL_VITA_ROOT, else vita_host.root. It holds data/
    (Vita3K's data folder, so data/Vita3K/ux0 is the emulated ux0:), radical/ (builds, locks) and out/ (runs)."""
    env = os.environ if env is None else env
    root = env.get("RADICAL_VITA_ROOT") or require("vita_host.root", env, config, "the Vita host's working folder")
    root = str(root).rstrip("/")
    if not root.startswith("/") or "'" in root or not root.strip("/"):
        raise Missing(f"vita_host.root must be an absolute POSIX folder other than / (got {root!r})")
    return root


def psp2cgc(env=None, config=None):
    """Optional path to a local psp2cgc shader compiler executable: RADICAL_PSP2CGC, else the local config's
    `psp2cgc` (with %VAR%, $VAR and ~ expanded), else None."""
    env = os.environ if env is None else env
    val = env.get("RADICAL_PSP2CGC")
    if val is None or val == "":
        val = get("psp2cgc", env=env, config=config)
    if val in (None, ""):
        return None
    return expand(val, env)


def vita_shaderc(env=None, config=None):
    """Optional path to a local vita-shaderc shader compiler executable: RADICAL_VITA_SHADERC, else the local config's
    `vita_shaderc` (with %VAR%, $VAR and ~ expanded), else None."""
    env = os.environ if env is None else env
    val = env.get("RADICAL_VITA_SHADERC")
    if val is None or val == "":
        val = get("vita_shaderc", env=env, config=config)
    if val in (None, ""):
        return None
    return expand(val, env)


def expand(value, env=None):
    """A path from the config with %VAR%, $VAR and ~ expanded (against env when given)."""
    env = os.environ if env is None else env
    lookup = {k.upper(): v for k, v in env.items()} if os.name == "nt" else dict(env)

    def var(m):
        name = next(g for g in m.groups() if g)
        got = lookup.get(name.upper() if os.name == "nt" else name)
        if got is None:
            raise Missing(f"a path in the local config names the environment variable {name}, which isn't set")
        return got

    text = re.sub(r"%(\w+)%|\$\{(\w+)\}|\$(\w+)", var, str(value))
    if text == "~" or text.startswith(("~/", "~\\")):
        text = str(Path.home()) + text[1:]
    return Path(text)


def main(argv=None):
    argv = sys.argv[1:] if argv is None else list(argv)
    if argv == ["path"]:
        print(path())
        return 0
    if len(argv) == 2 and argv[0] == "get":
        try:
            def _get_psp2cgc():
                v = psp2cgc()
                if v is None:
                    require("psp2cgc", why="local psp2cgc shader compiler")
                return str(v)

            def _get_vita_shaderc():
                v = vita_shaderc()
                if v is None:
                    require("vita_shaderc", why="local vita-shaderc shader compiler")
                return str(v)

            special = {
                "vita_host.ssh": vita_ssh,
                "vita_host.root": vita_root,
                "psp2cgc": _get_psp2cgc,
                "vita_shaderc": _get_vita_shaderc,
            }
            value = special[argv[1]]() if argv[1] in special else require(argv[1])
        except Missing as e:
            print(f"local_config.py: {e}", file=sys.stderr)
            return 3
        print(value if isinstance(value, str) else json.dumps(value))
        return 0
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
