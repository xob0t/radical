"""The methods a game's UnityEvents call, from its serialized data.

A UnityEvent's persistent calls are set up in the editor and stored in the scenes, prefabs and assets. At run time
UnityEventBase finds each method by reflection: by name, on the target object's own type, or, for a call without a
target (a static method), on the type its m_TargetAssemblyTypeName names. No IL names those methods or, often, the
target's type, so an AOT build that trims reflection (dn2cpp's --trim-reflection) must be told to keep them. This
lists them.

A PersistentCall is serialized (Unity 2020.2 and later) as
    m_Target                  PPtr<Object>   int32 file id, int64 path id
    m_TargetAssemblyTypeName  string         "Namespace.Type, Assembly"; empty in data older than the field, and cut
                                             short for a generic type ("GameFlagBase`1[[System.Boolean, mscorlib")
    m_MethodName              string
    m_Mode                    int32          PersistentListenerMode, 0..6
    m_Arguments               ArgumentCache  PPtr, string (the object argument's type), int32, float, string, bool
    m_CallState               int32          0..2
with each string an int32 length, its bytes and padding to 4. A player build's serialized files carry no type trees
for scripts, so this doesn't walk MonoBehaviours' fields: it finds that shape in their bytes, checking every field, so
another structure doesn't pass for one. Each call's target is then read: a MonoBehaviour's type is its MonoScript's
class, an engine object's is its class, named by the type name the call stores or by the schema's class table.

    python -I persistent_calls.py <Data folder> [--schema <typetrees>/<version>.bin] [--tsv out.tsv]
"""
import argparse
import re
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import engine_classes  # noqa: E402  (the type table's layout per format)
import unityfs  # noqa: E402

MODES = ("EventDefined", "Void", "Object", "Int", "Float", "String", "Bool")
MONO_BEHAVIOUR, MONO_SCRIPT = 114, 115
_RUN = re.compile(rb"[\x20-\x7e]{3,}")
_IDENT = re.compile(r"[A-Za-z_][A-Za-z0-9_]*\Z")
_TYPE = re.compile(r"[A-Za-z_][A-Za-z0-9_.`+<>\[\]=, ]*, [A-Za-z0-9_.\-]+\Z")


class Unreadable(Exception):
    pass


def serialized_files(data_dir):
    """The data folder's loose serialized files: levels, shared assets, resources and the game managers."""
    out = []
    for p in sorted(Path(data_dir).iterdir()):
        if not p.is_file():
            continue
        if unityfs.is_serialized_name(p.name):
            out.append(p)
    return out


# ---- a serialized file's object table (format 14 and later, little-endian metadata) ----

class SerializedFile:
    def __init__(self, path, data=None):
        self.name = Path(path).name if data is None else str(path)
        self.data = Path(path).read_bytes() if data is None else data
        d = self.data
        if len(d) < 20:
            raise Unreadable(f"{self.name}: too small")
        self.version = struct.unpack_from(">I", d, 8)[0]
        if not 14 <= self.version <= 23:
            raise Unreadable(f"{self.name}: format {self.version}")
        if self.version >= 22:
            meta_size, _, data_offset = struct.unpack_from(">IQQ", d, 20)
            p = 48
        else:
            meta_size, _, _, data_offset = struct.unpack_from(">IIII", d, 0)
            p = 20
        if d[16] != 0:
            raise Unreadable(f"{self.name}: big-endian metadata")
        self.data_offset = data_offset
        self.p = p
        self.unity_version = self._cstr()
        self.p += 4  # platform
        type_trees = self._u8() != 0
        self.class_ids = []
        for _ in range(self._i32()):
            class_id, self.p = engine_classes.type_entry(d, self.p, self.version, type_trees)
            self.class_ids.append(class_id)
        self.objects = {}
        for _ in range(self._i32()):
            self.p += (-self.p) % 4
            path_id = struct.unpack_from("<q", d, self.p)[0]
            self.p += 8
            if self.version >= 22:
                start = struct.unpack_from("<q", d, self.p)[0]
                self.p += 8
            else:
                start = struct.unpack_from("<I", d, self.p)[0]
                self.p += 4
            size, type_index = struct.unpack_from("<Ii", d, self.p)
            self.p += 8
            if self.version < 16:
                # The type is named by its class ID (a script's own negative one); the object's class follows.
                class_id = struct.unpack_from("<H", d, self.p)[0]
                self.p += 2
            else:
                class_id = self.class_ids[type_index]
            if self.version < 17:
                self.p += 2  # script type index
            if self.version in (15, 16):
                self.p += 1  # stripped
            self.objects[path_id] = (data_offset + start, size, class_id)
        for _ in range(self._i32()):  # script types
            self.p += 4
            self.p += (-self.p) % 4
            self.p += 8
        self.externals = []
        for _ in range(self._i32()):
            self._cstr()
            self.p += 20  # guid, type
            ext = self._cstr().replace("\\", "/")
            low = ext.lower()
            if low.startswith("archive:/"):
                ext = ext.rsplit("/", 1)[-1]
            else:
                ext = ext.lstrip("/")
            self.externals.append(ext)
        self.p = 0

    def _u8(self):
        v = self.data[self.p]
        self.p += 1
        return v

    def _i32(self):
        v = struct.unpack_from("<i", self.data, self.p)[0]
        self.p += 4
        return v

    def _cstr(self):
        end = self.data.index(b"\0", self.p)
        s = self.data[self.p:end].decode("utf-8", "replace")
        self.p = end + 1
        return s

    def object_at(self, offset):
        """(path id, start, size, class id) of the object holding `offset`, or None."""
        for path_id, (start, size, class_id) in self.objects.items():
            if start <= offset < start + size:
                return path_id, start, size, class_id
        return None


class Files:
    """The data folder's serialized files (loose or inside data.unity3d), read on first use, and how a PPtr resolves."""

    def __init__(self, data_dir):
        self.dir = Path(data_dir)
        self.cache = {}
        self.errors = []
        self._loose = {
            p.name.lower(): p for p in sorted(self.dir.iterdir()) if p.is_file()
        } if self.dir.is_dir() else {}
        self._bundle = None
        bundle = self._loose.get("data.unity3d")
        if bundle is not None:
            try:
                self._bundle = unityfs.UnityFS(bundle)
            except (unityfs.UnityFSError, OSError, struct.error, ValueError) as e:
                self._bundle = None
                self.errors.append((bundle.name, str(e)))

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, tb):
        self.close()
        return False

    def close(self):
        if self._bundle is not None:
            self._bundle.close()
            self._bundle = None
        self.cache.clear()

    def names(self):
        """Sorted serialized file names across loose files and data.unity3d (loose files override matching path)."""
        out = []
        seen = set()
        for p in serialized_files(self.dir):
            out.append(p.name)
            seen.add(p.name.lower())
        if self._bundle is not None:
            for entry in self._bundle.serialized_entries():
                norm = unityfs.normalize_path(entry.path)
                if norm not in seen:
                    out.append(entry.path)
                    seen.add(norm)
        return out

    def get(self, name):
        norm = unityfs.normalize_path(name)
        # Match runtime AssetDatabase::open_member: exact loose path in data_dir first (no basename fallback
        # for nested paths, so a loose root file never shadows an explicit nested bundle member), then bundle.
        loose = self._loose.get(norm)
        if loose is None and "/" in norm:
            loose = unityfs.find_loose_file(self.dir, name)
        cache_key = ("loose", norm) if loose is not None else ("bundle", norm)
        if cache_key not in self.cache:
            sf = None
            if loose is not None:
                try:
                    sf = SerializedFile(loose)
                except (Unreadable, struct.error, ValueError, IndexError):
                    sf = None
            elif self._bundle is not None:
                entry = self._bundle.find_entry(name)
                if entry is not None:
                    try:
                        sf = SerializedFile(entry.path, data=self._bundle.read_entry(entry))
                    except (Unreadable, unityfs.UnityFSError, struct.error, ValueError, IndexError) as e:
                        self.errors.append((entry.path, str(e)))
                        sf = None
            self.cache[cache_key] = sf
        return self.cache[cache_key]

    def resolve(self, f, file_id, path_id):
        """(file, object) a PPtr in file f names, or None."""
        if file_id == 0:
            target = f
        elif 0 < file_id <= len(f.externals):
            target = self.get(f.externals[file_id - 1])
        else:
            return None
        if target is None or path_id not in target.objects:
            return None
        return target, target.objects[path_id]


def _string(data, at, limit, printable=True):
    """(text, end) of the aligned string at `at`, or None."""
    if at < 0 or at + 4 > len(data):
        return None
    n = struct.unpack_from("<i", data, at)[0]
    if n < 0 or n > limit or at + 4 + n > len(data):
        return None
    raw = data[at + 4:at + 4 + n]
    if printable and any(b < 0x20 or b > 0x7e for b in raw):
        return None
    end = at + 4 + n
    end += (-end) % 4  # relative to the object, whose start is aligned to 8
    if end > len(data) or any(data[at + 4 + n:end]):
        return None
    try:
        return raw.decode("utf-8"), end
    except UnicodeDecodeError:
        return None


def _pptr(data, at):
    """(file id, path id) at `at`, or None."""
    if at < 0 or at + 12 > len(data):
        return None
    file_id, path_id = struct.unpack_from("<iq", data, at)
    return (file_id, path_id) if 0 <= file_id < 1 << 16 else None


def parse_call(data, at):
    """The PersistentCall serialized at `at` (its m_Target), as a dict, or None."""
    target = _pptr(data, at)
    if target is None:
        return None
    s = _string(data, at + 12, 1024)
    if not s:
        return None
    type_name, p = s
    if type_name and not _TYPE.match(type_name):
        return None
    s = _string(data, p, 512)
    if not s or not _IDENT.match(s[0]):
        return None
    method, p = s
    if p + 4 > len(data):
        return None
    mode = struct.unpack_from("<i", data, p)[0]
    if not 0 <= mode < len(MODES):
        return None
    p += 4
    if _pptr(data, p) is None:  # m_ObjectArgument
        return None
    s = _string(data, p + 12, 1024)
    if not s or (s[0] and not _TYPE.match(s[0])):
        return None
    arg_type, p = s
    p += 8  # m_IntArgument, m_FloatArgument
    s = _string(data, p, 1 << 16, printable=False)  # m_StringArgument: any text
    if not s:
        return None
    p = s[1]
    if p + 8 > len(data) or data[p] > 1 or any(data[p + 1:p + 4]):  # m_BoolArgument, aligned
        return None
    state = struct.unpack_from("<i", data, p + 4)[0]
    if not 0 <= state <= 2:
        return None
    return {"target": target, "type": type_name, "method": method, "mode": MODES[mode], "arg_type": arg_type,
            "state": state, "end": p + 8}


def in_call_array(found, at, data):
    """Whether the call at `at` is one of a whole m_Calls array: an int32 count, then that many calls back to back."""
    ends = {c["end"]: a for a, c in found.items()}
    first = at
    while first in ends:  # back to the first call of the run
        first = ends[first]
    if first < 4:
        return False
    count = struct.unpack_from("<i", data, first - 4)[0]
    n, p = 0, first
    while p in found:
        n += 1
        p = found[p]["end"]
    return count == n


def scan_bytes(data, start=0, end=None):
    """Every PersistentCall in data[start:end]: a list of (offset, call)."""
    found = {}
    for m in _RUN.finditer(data, start, len(data) if end is None else end):
        # A string's length precedes it, and its first byte may itself be printable: try each aligned start.
        lo, hi = m.start(), m.end()
        for t in range(lo + (-lo) % 4, hi, 4):
            # As m_TargetAssemblyTypeName (a PPtr before its length) or as m_MethodName after an empty type name.
            for at in (t - 16, t - 20):
                if at in found or at < start:
                    continue
                call = parse_call(data, at)
                if call:
                    found[at] = call
    return sorted(found.items())


def monoscript_type(f, start, size):
    """("Namespace.Class", "Assembly") of the MonoScript at `start`, or None."""
    d = f.data
    s = _string(d, start, 1024)  # m_Name
    if not s:
        return None
    p = s[1] + 4 + 16  # m_ExecutionOrder, m_PropertiesHash
    cls = _string(d, p, 1024)
    ns = cls and _string(d, cls[1], 1024)
    asm = ns and _string(d, ns[1], 1024)
    if not asm or asm[1] > start + size:
        return None
    name = f"{ns[0]}.{cls[0]}" if ns[0] else cls[0]
    assembly = asm[0][:-4] if asm[0].lower().endswith(".dll") else asm[0]
    return name, assembly


def target_type(files, f, target, class_names):
    """("Namespace.Type", "Assembly") of the object a call targets, or None (no target, or one this can't read).
    A MonoBehaviour's is its script's class; an engine object's is its class (assembly None: its UnityEngine module)."""
    hit = files.resolve(f, *target)
    if hit is None:
        return None
    tf, (start, size, class_id) = hit
    if class_id != MONO_BEHAVIOUR:
        name = class_names.get(class_id)
        return (f"UnityEngine.{name}", None) if name else ("#" + str(class_id), None)
    # MonoBehaviour: m_GameObject PPtr, m_Enabled (aligned), m_Script PPtr.
    script = _pptr(tf.data, start + 16)
    if script is None:
        return None
    sh = files.resolve(tf, *script)
    if sh is None or sh[1][2] != MONO_SCRIPT:
        return None
    return monoscript_type(sh[0], sh[1][0], sh[1][1])


def schema_class_names(path):
    """{class id: name} from a schema written by tools/typetrees/gen_schema.py."""
    d = Path(path).read_bytes()
    if d[:4] != b"RTTS":
        raise Unreadable(f"{path}: not a schema")
    p = 8

    def u32():
        nonlocal p
        v = struct.unpack_from("<I", d, p)[0]
        p += 4
        return v

    def wstr():
        nonlocal p
        n = u32()
        s = d[p:p + n].decode("utf-8")
        p += n
        return s

    wstr(), wstr()  # version, source
    strings = [wstr() for _ in range(u32())]
    common = u32()
    p += 8 * common  # common strings
    names = {}
    for _ in range(u32()):
        class_id, name, _base, _flags, _ver, nodes = struct.unpack_from("<iIIIQI", d, p)
        p += 28 + 20 * nodes
        names[class_id] = strings[name]
    return names


def _is_ui_toolkit_script(type_name, asm):
    return (asm.lower() == "unityengine.uielementsmodule"
            or type_name == "UnityEngine.UIElements"
            or type_name.startswith("UnityEngine.UIElements."))


def uses_ui_toolkit(data_dir):
    """Return the first UIElements MonoScript (type_name, assembly) actually used by the game's serialized data,
    or None.

    A scene or prefab can hold a UIDocument or other UIElements component without any game script referencing
    UnityEngine.UIElementsModule in IL. Unity 6's globalgamemanagers.assets also registers the UnityEngine.UI
    interop bridge MonoScripts (PanelEventHandler, PanelRaycaster, UIToolkitInteroperabilityBridge,
    WorldDocumentRaycaster) for every UGUI game even when nothing instantiates them, so we keep UI Toolkit if:
      1. any MonoScript names UnityEngine.UIElementsModule (e.g. UIDocument, PanelSettings), or
      2. any serialized MonoBehaviour actually references a UnityEngine.UIElements* MonoScript."""
    with Files(data_dir) as files:
        for name in files.names():
            f = files.get(name)
            if f is None:
                continue
            for start, size, class_id in f.objects.values():
                if class_id == MONO_SCRIPT:
                    hit = monoscript_type(f, start, size)
                    if hit and hit[1].lower() == "unityengine.uielementsmodule":
                        return hit
                elif class_id == MONO_BEHAVIOUR:
                    script = _pptr(f.data, start + 16)
                    if script is None:
                        continue
                    sh = files.resolve(f, *script)
                    if sh is None or sh[1][2] != MONO_SCRIPT:
                        continue
                    hit = monoscript_type(sh[0], sh[1][0], sh[1][1])
                    if hit and _is_ui_toolkit_script(hit[0], hit[1]):
                        return hit
    return None


def split_type(name):
    """("Namespace.Type", "Assembly") of an assembly-qualified type name."""
    t, _, asm = name.rpartition(", ")
    return t.strip(), asm.strip()


def scan(data_dir, class_names=None):
    """The persistent calls' targets, {(assembly, type, method): {"modes", "arg_types", "count"}}, and the calls
    nothing resolved.

    A call keeps the type of the object it targets (Unity reflects over target.GetType()). One without a target is a
    static method on the type it names. The type a call names is kept too: it is where the editor found the method."""
    class_names = class_names or {}
    targets, unresolved = {}, []

    def add(asm, type_name, call):
        e = targets.setdefault((asm or "", type_name, call["method"]),
                               {"modes": set(), "arg_types": set(), "count": 0})
        e["modes"].add(call["mode"])
        if call["mode"] == "Object" and call["arg_type"]:
            e["arg_types"].add(call["arg_type"])
        e["count"] += 1

    with Files(data_dir) as files:
        for name in files.names():
            f = files.get(name)
            if f is None:
                continue
            calls = scan_bytes(f.data, f.data_offset)
            by_offset = dict(calls)
            for at, c in calls:
                if not c["type"]:
                    # The editor writes the type name of every call it serializes (PersistentCall.OnBeforeSerialize), but
                    # data upgraded from a Unity older than the field (2020.2) keeps the calls it never reserialized
                    # without one. Such a call counts only when its target is an object whose type is read here; bytes of
                    # another structure that look like a call point at nothing (or at no object of a readable type), and
                    # aren't a whole m_Calls array (its count, then that many calls back to back): strings after a PPtr
                    # (an FMOD emitter's event name, PreloadData's asset list) can pass for one call, not for an array.
                    # An engine object's EventDefined (mode 0) call is still too weak a shape, and isn't taken.
                    if c["target"] == (0, 0) or not in_call_array(by_offset, at, f.data):
                        continue
                    t = target_type(files, f, c["target"], class_names)
                    if not t or t[0].startswith("#") or (t[1] is None and c["mode"] == "EventDefined"):
                        continue
                    add(t[1] or "", t[0], c)
                    continue
                named = split_type(c["type"])
                # A cut-short generic name ("Base`1[[Arg, mscorlib") names no type.
                if "[[" in named[0] and not named[0].endswith("]]"):
                    named = None
                if c["target"] == (0, 0):
                    if named:
                        add(named[1], named[0], c)
                    else:
                        unresolved.append((name, at, c["method"], "no target, and a generic type name cut short"))
                    continue
                t = target_type(files, f, c["target"], class_names)
                if t and not t[0].startswith("#"):
                    add(t[1] or (named[1] if named else ""), t[0], c)
                elif named:
                    add(named[1], named[0], c)
                elif t:
                    unresolved.append((name, at, c["method"], f"engine class {t[0][1:]}, and no schema names it"))
                    continue
                else:
                    # Neither a type name nor an object it points at: bytes of another structure that look like a call
                    # (or a call whose target is gone, which Unity can't make either).
                    continue
                if named and t and not t[0].startswith("#") and named[0] != t[0]:
                    add(named[1], named[0], c)
        for err_name, why in files.errors:
            unresolved.append((err_name, 0, "<bundle>", why))
    return targets, unresolved


def write_tsv(targets, path):
    """assembly, type, method, modes, arg_types: the file RadicalDn2Cpp's --persistent-calls reads. Sorted, so its
    digest is stable."""
    lines = ["# assembly\ttype\tmethod\tmodes\targ_types (tools/recovered/persistent_calls.py)"]
    for (asm, type_name, method), e in sorted(targets.items()):
        arg_types = ";".join(sorted(e.get("arg_types") or ()))
        lines.append(f"{asm}\t{type_name}\t{method}\t{','.join(sorted(e['modes']))}\t{arg_types}")
    Path(path).write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("data", help="the game's Data folder")
    ap.add_argument("--schema", help="a schema (tools/typetrees) for the names of engine classes a call targets")
    ap.add_argument("--tsv", help="write the targets for RadicalDn2Cpp --persistent-calls")
    a = ap.parse_args(argv)
    targets, unresolved = scan(a.data, schema_class_names(a.schema) if a.schema else None)
    for (asm, type_name, method), e in sorted(targets.items()):
        print(f"{asm}\t{type_name}\t{method}\t{','.join(sorted(e['modes']))}\t{e['count']}")
    print(f"{len(targets)} methods on their targets' types, {sum(e['count'] for e in targets.values())} calls; "
          f"{len(unresolved)} calls unresolved", file=sys.stderr)
    for name, at, method, why in unresolved[:20]:
        print(f"  unresolved: {name} at {at}: {method} ({why})", file=sys.stderr)
    if a.tsv:
        write_tsv(targets, a.tsv)
    return 1 if unresolved else 0


if __name__ == "__main__":
    sys.exit(main())


