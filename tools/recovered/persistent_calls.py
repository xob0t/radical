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
from concurrent.futures import ThreadPoolExecutor
import os
import re
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import engine_classes  # noqa: E402  (the type table's layout per format)
import unityfs  # noqa: E402

MODES = ("EventDefined", "Void", "Object", "Int", "Float", "String", "Bool")
MONO_BEHAVIOUR, MONO_SCRIPT = 114, 115
# Both candidate strings are length-prefixed (<=1024), little-endian and
# begin with an identifier. Match the two zero high bytes of their length
# in the regex engine instead of parsing every word of every printable run.
_NAME_START = re.compile(rb"\x00\x00[A-Za-z_][\x20-\x7e]{2}")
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

_MAX_META_SIZE = 256 << 20


def _parse_meta(name, read_slice):
    """Parse a serialized file's header, type table, object table, and externals using only header + metadata reads."""
    head = read_slice(0, 48)
    if len(head) < 20:
        raise Unreadable(f"{name}: too small")
    version = struct.unpack_from(">I", head, 8)[0]
    if not 14 <= version <= 23:
        raise Unreadable(f"{name}: format {version}")
    if head[16] != 0:
        raise Unreadable(f"{name}: big-endian metadata")
    if version >= 22:
        if len(head) < 48:
            raise Unreadable(f"{name}: truncated format-22 header")
        meta_size, _, data_offset = struct.unpack_from(">IQQ", head, 20)
        header_size = 48
    else:
        meta_size, _, _, data_offset = struct.unpack_from(">IIII", head, 0)
        header_size = 20
    if meta_size > _MAX_META_SIZE:
        raise Unreadable(f"{name}: metadata size {meta_size} out of range")
    # Read from offset 0 so 4-byte alignment matches absolute file offsets, like Unity's.
    d = read_slice(0, header_size + meta_size)
    if len(d) < header_size + meta_size:
        raise Unreadable(f"{name}: truncated metadata")
    p = header_size

    def cstr():
        nonlocal p
        end = d.index(b"\0", p)
        s = d[p:end].decode("utf-8", "replace")
        p = end + 1
        return s

    def i32():
        nonlocal p
        v = struct.unpack_from("<i", d, p)[0]
        p += 4
        return v

    unity_version = cstr()
    p += 4  # platform
    type_trees = d[p] != 0
    p += 1
    type_count = i32()
    if type_count < 0:
        raise Unreadable(f"{name}: invalid type count {type_count}")
    class_ids = []
    for _ in range(type_count):
        class_id, p = engine_classes.type_entry(d, p, version, type_trees)
        class_ids.append(class_id)
    obj_count = i32()
    if obj_count < 0:
        raise Unreadable(f"{name}: invalid object count {obj_count}")
    objects = {}
    for _ in range(obj_count):
        p += (-p) % 4
        path_id = struct.unpack_from("<q", d, p)[0]
        p += 8
        if version >= 22:
            start = struct.unpack_from("<Q", d, p)[0]
            p += 8
        else:
            start = struct.unpack_from("<I", d, p)[0]
            p += 4
        size, type_index = struct.unpack_from("<Ii", d, p)
        p += 8
        if version < 16:
            # The type is named by its class ID (a script's own negative one); the object's class follows.
            class_id = struct.unpack_from("<H", d, p)[0]
            p += 2
        else:
            if not 0 <= type_index < len(class_ids):
                raise Unreadable(f"{name}: object type index {type_index} out of range")
            class_id = class_ids[type_index]
        if version < 17:
            p += 2  # script type index
        if version in (15, 16):
            p += 1  # stripped
        objects[path_id] = (data_offset + start, size, class_id)
    script_count = i32()
    if script_count < 0:
        raise Unreadable(f"{name}: invalid script count {script_count}")
    for _ in range(script_count):  # script types
        p += 4
        p += (-p) % 4
        p += 8
    ext_count = i32()
    if ext_count < 0:
        raise Unreadable(f"{name}: invalid externals count {ext_count}")
    externals = []
    for _ in range(ext_count):
        cstr()
        p += 20  # guid, type
        ext = cstr().replace("\\", "/")
        low = ext.lower()
        if low.startswith("archive:/"):
            ext = ext.rsplit("/", 1)[-1]
        else:
            ext = ext.lstrip("/")
        externals.append(ext)
    return version, data_offset, unity_version, class_ids, objects, externals


class SerializedFile:
    def __init__(self, path, data=None):
        self.name = Path(path).name if data is None else str(path)
        self.data = Path(path).read_bytes() if data is None else data
        d = self.data
        (
            self.version,
            self.data_offset,
            self.unity_version,
            self.class_ids,
            self.objects,
            self.externals,
        ) = _parse_meta(self.name, lambda off, size: d[off:off + size])
        self.p = 0

    def object_at(self, offset):
        """(path id, start, size, class id) of the object holding `offset`, or None."""
        for path_id, (start, size, class_id) in self.objects.items():
            if start <= offset < start + size:
                return path_id, start, size, class_id
        return None


def _file_reader(f):
    def _read(off, size):
        f.seek(off)
        return f.read(size)
    return _read


def _read_object_ranges(read_slice, items, max_gap=8192, max_chunk=1 << 20):
    """Yield (path_id, start, size, bytes) for sorted (path_id, start, size) items, coalescing nearby ranges
    so uncompressed bundles avoid thousands of tiny seeks while skipping large non-script assets completely."""
    groups = []
    cur_start = 0
    cur_end = 0
    cur_items = []
    for path_id, start, size in items:
        if size <= 0:
            continue
        end = start + size
        if not cur_items:
            cur_start, cur_end, cur_items = start, end, [(path_id, start, size)]
        elif start >= cur_start and start - cur_end <= max_gap and max(cur_end, end) - cur_start <= max_chunk:
            cur_end = max(cur_end, end)
            cur_items.append((path_id, start, size))
        else:
            groups.append((cur_start, cur_end, cur_items))
            cur_start, cur_end, cur_items = start, end, [(path_id, start, size)]
    if cur_items:
        groups.append((cur_start, cur_end, cur_items))

    for chunk_start, chunk_end, group in groups:
        buf = read_slice(chunk_start, chunk_end - chunk_start)
        for path_id, start, size in group:
            rel = start - chunk_start
            yield path_id, start, size, buf[rel:rel + size]


class _ScannedFile:
    __slots__ = ("name", "bundle_key", "norm_path", "base_name", "externals",
                 "object_classes", "monoscripts", "mb_scripts", "calls")

    def __init__(self, name, bundle_key, norm_path, externals, object_classes, monoscripts, mb_scripts, calls):
        self.name = name
        self.bundle_key = bundle_key
        self.norm_path = norm_path
        self.base_name = norm_path.rsplit("/", 1)[-1]
        self.externals = externals
        self.object_classes = object_classes
        self.monoscripts = monoscripts
        self.mb_scripts = mb_scripts
        self.calls = calls


def _scan_serialized_entry(name, norm_path, bundle_key, read_slice, *, scan_calls=True, read_mb_scripts=True):
    """Parse metadata and read only class-115 (MonoScript) and class-114 (MonoBehaviour) object byte ranges."""
    _version, _data_offset, _unity_version, class_ids, objects, externals = _parse_meta(name, read_slice)
    object_classes = {pid: cid for pid, (_start, _size, cid) in objects.items()}
    class_set = set(class_ids)
    monoscripts = {}
    if MONO_SCRIPT in class_set:
        ms_items = sorted(
            ((pid, start, size) for pid, (start, size, cid) in objects.items() if cid == MONO_SCRIPT),
            key=lambda x: x[1],
        )
        for pid, _start, _size, obj_data in _read_object_ranges(read_slice, ms_items):
            hit = _monoscript_type_bytes(obj_data, 0, len(obj_data))
            if hit is not None:
                monoscripts[pid] = hit

    mb_scripts = {}
    calls = []
    if MONO_BEHAVIOUR in class_set:
        if scan_calls:
            mb_items = sorted(
                ((pid, start, size) for pid, (start, size, cid) in objects.items() if cid == MONO_BEHAVIOUR),
                key=lambda x: x[1],
            )
            for pid, start, _size, obj_data in _read_object_ranges(read_slice, mb_items):
                script = _pptr(obj_data, 16)
                if script is not None:
                    mb_scripts[pid] = script
                obj_calls = scan_bytes(obj_data, 0, len(obj_data))
                if obj_calls:
                    by_off = dict(obj_calls)
                    for at, c in obj_calls:
                        is_arr = False if c["type"] else in_call_array(by_off, at, obj_data)
                        calls.append((start + at, c, is_arr))
        elif read_mb_scripts:
            mb_items = sorted(
                ((pid, start, min(size, 28)) for pid, (start, size, cid) in objects.items()
                 if cid == MONO_BEHAVIOUR and size >= 28),
                key=lambda x: x[1],
            )
            for pid, _start, _size, obj_data in _read_object_ranges(read_slice, mb_items):
                script = _pptr(obj_data, 16)
                if script is not None:
                    mb_scripts[pid] = script

    return _ScannedFile(name, bundle_key, norm_path, externals, object_classes, monoscripts, mb_scripts, calls)


def _scan_loose_path(path, name, norm_path, *, scan_calls=True, read_mb_scripts=True):
    with open(path, "rb") as f:
        return _scan_serialized_entry(
            name, norm_path, None, _file_reader(f), scan_calls=scan_calls, read_mb_scripts=read_mb_scripts,
        )


def _scan_streaming_bundle(data_dir, bundle_path, *, scan_calls=True, read_mb_scripts=True):
    """Scan all serialized entries inside one StreamingAssets bundle and close its FD immediately."""
    rel = bundle_path.relative_to(data_dir).as_posix()
    local_files = []
    local_errors = []
    try:
        with unityfs.UnityFS(bundle_path) as fs:
            for entry in fs.serialized_entries():
                label = f"{rel}:{entry.path}"
                norm = unityfs.normalize_path(entry.path)
                try:
                    sf = _scan_serialized_entry(
                        label, norm, rel,
                        lambda off, size, _e=entry: fs.read_slice(_e, off, size),
                        scan_calls=scan_calls, read_mb_scripts=read_mb_scripts,
                    )
                    local_files.append(sf)
                except (Unreadable, unityfs.UnityFSError, struct.error, ValueError, IndexError) as e:
                    local_errors.append((label, str(e)))
    except (unityfs.UnityFSError, OSError, struct.error, ValueError) as e:
        local_errors.append((rel, str(e)))
    return rel, local_files, local_errors


class _Index:
    """In-memory index over all serialized files (loose, data.unity3d, and StreamingAssets bundles) with zero
    open bundle FDs retained after construction."""

    def __init__(self, data_dir, *, scan_calls=True, read_mb_scripts=True):
        self.dir = Path(data_dir)
        self.ordered_files = []
        self.errors = []
        self._loose_by_path = {}
        self._loose_miss = set()
        self._data_bundle_by_path = {}
        self._data_bundle_by_base = {}
        self._by_bundle = {}
        self._by_bundle_base = {}
        self._streaming_by_path = {}
        self._streaming_by_base = {}

        seen_root = set()
        if self.dir.is_dir():
            for p in serialized_files(self.dir):
                norm = p.name.lower()
                seen_root.add(norm)
                try:
                    sf = _scan_loose_path(p, p.name, norm, scan_calls=scan_calls, read_mb_scripts=read_mb_scripts)
                except (Unreadable, OSError, struct.error, ValueError, IndexError):
                    self._loose_miss.add(norm)
                    continue
                self._loose_by_path[norm] = sf
                self.ordered_files.append(sf)

        data_bundle = unityfs.find_loose_file(self.dir, "data.unity3d")
        if data_bundle is not None:
            try:
                with unityfs.UnityFS(data_bundle) as fs:
                    for entry in fs.serialized_entries():
                        norm = unityfs.normalize_path(entry.path)
                        if norm in seen_root:
                            continue
                        seen_root.add(norm)
                        loose = unityfs.find_loose_file(self.dir, entry.path)
                        if loose is not None:
                            try:
                                sf = _scan_loose_path(
                                    loose, entry.path, norm, scan_calls=scan_calls, read_mb_scripts=read_mb_scripts,
                                )
                            except (Unreadable, OSError, struct.error, ValueError, IndexError):
                                self._loose_miss.add(norm)
                                continue
                            self._loose_by_path[norm] = sf
                            self.ordered_files.append(sf)
                        else:
                            try:
                                sf = _scan_serialized_entry(
                                    entry.path, norm, "data.unity3d",
                                    lambda off, size, _e=entry: fs.read_slice(_e, off, size),
                                    scan_calls=scan_calls, read_mb_scripts=read_mb_scripts,
                                )
                            except (Unreadable, unityfs.UnityFSError, struct.error, ValueError, IndexError) as e:
                                self.errors.append((entry.path, str(e)))
                                continue
                            self._data_bundle_by_path[norm] = sf
                            self._data_bundle_by_base.setdefault(sf.base_name, sf)
                            self.ordered_files.append(sf)
            except (unityfs.UnityFSError, OSError, struct.error, ValueError) as e:
                self.errors.append((data_bundle.name, str(e)))

        bundles = unityfs.streaming_bundles(self.dir)
        if len(bundles) >= 4:
            workers = min(8, os.cpu_count() or 4)
            with ThreadPoolExecutor(max_workers=workers) as ex:
                results = list(ex.map(
                    lambda b: _scan_streaming_bundle(
                        self.dir, b, scan_calls=scan_calls, read_mb_scripts=read_mb_scripts),
                    bundles,
                ))
        else:
            results = [
                _scan_streaming_bundle(self.dir, b, scan_calls=scan_calls, read_mb_scripts=read_mb_scripts)
                for b in bundles
            ]
        for rel, local_files, local_errors in results:
            self.errors.extend(local_errors)
            if not local_files:
                continue
            bmap = self._by_bundle.setdefault(rel, {})
            bbase = self._by_bundle_base.setdefault(rel, {})
            for sf in local_files:
                self.ordered_files.append(sf)
                bmap[sf.norm_path] = sf
                bbase.setdefault(sf.base_name, sf)
                self._streaming_by_path.setdefault(sf.norm_path, []).append(sf)
                self._streaming_by_base.setdefault(sf.base_name, []).append(sf)

    def _get_loose(self, ext, norm):
        sf = self._loose_by_path.get(norm)
        if sf is not None or norm in self._loose_miss:
            return sf
        loose = unityfs.find_loose_file(self.dir, ext)
        if loose is None:
            self._loose_miss.add(norm)
            return None
        try:
            sf = _scan_loose_path(loose, ext, norm, scan_calls=False, read_mb_scripts=True)
        except (Unreadable, OSError, struct.error, ValueError, IndexError):
            self._loose_miss.add(norm)
            return None
        self._loose_by_path[norm] = sf
        return sf

    def resolve_object(self, sf, file_id, path_id):
        """(target_file, class_id) a PPtr in scanned file `sf` names, or None."""
        if file_id == 0:
            cid = sf.object_classes.get(path_id)
            return (sf, cid) if cid is not None else None
        if not (0 < file_id <= len(sf.externals)):
            return None
        ext = sf.externals[file_id - 1]
        norm = unityfs.normalize_path(ext)
        base = norm.rsplit("/", 1)[-1]
        seen = set()

        def try_file(cand):
            if cand is None or id(cand) in seen:
                return None
            seen.add(id(cand))
            cid = cand.object_classes.get(path_id)
            return (cand, cid) if cid is not None else None

        # 1. Intra-bundle external inside the same StreamingAssets bundle.
        if sf.bundle_key in self._by_bundle:
            hit = try_file(self._by_bundle[sf.bundle_key].get(norm))
            if hit is not None:
                return hit
            hit = try_file(self._by_bundle_base[sf.bundle_key].get(base))
            if hit is not None:
                return hit

        # 2. Exact loose file path in data_dir (no basename fallback for nested paths).
        hit = try_file(self._get_loose(ext, norm))
        if hit is not None:
            return hit

        # 3. data.unity3d (exact normalized path, or basename if ext has no '/').
        hit = try_file(self._data_bundle_by_path.get(norm))
        if hit is not None:
            return hit
        if "/" not in norm:
            hit = try_file(self._data_bundle_by_base.get(base))
            if hit is not None:
                return hit

        # 4. Cross-bundle StreamingAssets entries (e.g. CAB-* monoscript or shared asset bundles).
        for cand in self._streaming_by_path.get(norm, ()):
            hit = try_file(cand)
            if hit is not None:
                return hit
        for cand in self._streaming_by_base.get(base, ()):
            hit = try_file(cand)
            if hit is not None:
                return hit
        return None

    def target_type(self, sf, target, class_names):
        """("Namespace.Type", "Assembly") of the object a call targets, or None."""
        hit = self.resolve_object(sf, target[0], target[1])
        if hit is None:
            return None
        tf, class_id = hit
        if class_id != MONO_BEHAVIOUR:
            name = class_names.get(class_id)
            return (f"UnityEngine.{name}", None) if name else ("#" + str(class_id), None)
        script = tf.mb_scripts.get(target[1])
        if script is None:
            return None
        sh = self.resolve_object(tf, script[0], script[1])
        if sh is None or sh[1] != MONO_SCRIPT:
            return None
        return sh[0].monoscripts.get(script[1])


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
    for m in _NAME_START.finditer(data, start, len(data) if end is None else end):
        t = m.start() + 2
        if t % 4:
            continue
        # The type name follows a PPtr and a length. Older calls without a
        # type name have an extra zero length before the method length.
        for at in (t - 16, t - 20):
            if at < start or at in found:
                continue
            call = parse_call(data, at)
            if call:
                found[at] = call
    return sorted(found.items())


def _monoscript_type_bytes(d, start=0, size=None):
    """("Namespace.Class", "Assembly") of the MonoScript bytes at `start`, or None."""
    end = len(d) if size is None else min(len(d), start + size)
    s = _string(d, start, 1024)  # m_Name
    if not s:
        return None
    p = s[1] + 4 + 16  # m_ExecutionOrder, m_PropertiesHash
    cls = _string(d, p, 1024)
    ns = cls and _string(d, cls[1], 1024)
    asm = ns and _string(d, ns[1], 1024)
    if not asm or asm[1] > end:
        return None
    name = f"{ns[0]}.{cls[0]}" if ns[0] else cls[0]
    assembly = asm[0][:-4] if asm[0].lower().endswith(".dll") else asm[0]
    return name, assembly


def monoscript_type(f, start, size):
    """("Namespace.Class", "Assembly") of the MonoScript at `start`, or None."""
    return _monoscript_type_bytes(f.data, start, size)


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
    idx = _Index(data_dir, scan_calls=False, read_mb_scripts=True)
    for sf in idx.ordered_files:
        for hit in sf.monoscripts.values():
            if hit[1].lower() == "unityengine.uielementsmodule":
                return hit
        for script in sf.mb_scripts.values():
            sh = idx.resolve_object(sf, script[0], script[1])
            if sh is None or sh[1] != MONO_SCRIPT:
                continue
            hit = sh[0].monoscripts.get(script[1])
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

    idx = _Index(data_dir, scan_calls=True, read_mb_scripts=True)
    for sf in idx.ordered_files:
        for at, c, is_arr in sf.calls:
            if not c["type"]:
                # The editor writes the type name of every call it serializes (PersistentCall.OnBeforeSerialize), but
                # data upgraded from a Unity older than the field (2020.2) keeps the calls it never reserialized
                # without one. Such a call counts only when its target is an object whose type is read here; bytes of
                # another structure that look like a call point at nothing (or at no object of a readable type), and
                # aren't a whole m_Calls array (its count, then that many calls back to back): strings after a PPtr
                # (an FMOD emitter's event name, PreloadData's asset list) can pass for one call, not for an array.
                # An engine object's EventDefined (mode 0) call is still too weak a shape, and isn't taken.
                if c["target"] == (0, 0) or not is_arr:
                    continue
                t = idx.target_type(sf, c["target"], class_names)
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
                    unresolved.append((sf.name, at, c["method"], "no target, and a generic type name cut short"))
                continue
            t = idx.target_type(sf, c["target"], class_names)
            if t and not t[0].startswith("#"):
                add(t[1] or (named[1] if named else ""), t[0], c)
            elif named:
                add(named[1], named[0], c)
            elif t:
                unresolved.append((sf.name, at, c["method"], f"engine class {t[0][1:]}, and no schema names it"))
                continue
            else:
                # Neither a type name nor an object it points at: bytes of another structure that look like a call
                # (or a call whose target is gone, which Unity can't make either).
                continue
            if named and t and not t[0].startswith("#") and named[0] != t[0]:
                add(named[1], named[0], c)
    for err_name, why in idx.errors:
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


