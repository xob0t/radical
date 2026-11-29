"""Compare radical-dump against UnityPy for every object in every serialized file of a game.

    python -I tools/typetrees/verify.py "<game>_Data" [--dump build/radical-dump.exe]
                                       [--schemas work/typetrees] [--out work/verify]

Checks, per file:
  1. the file set: radical-dump's discovery finds every serialized file UnityPy can open;
  2. the object table: path ids, class ids, offsets and sizes, in order;
  3. the generic walker: every object decodes; its canonical text (a "path=value" line per
     leaf, see runtime/serialize/value.h) matches the same text built from UnityPy's
     read_typetree, compared by CRC32 and line count; whether all bytes were consumed;
  4. the typed bindings: for the classes in runtime/serialize/classes.h, the values the read
     programs produce (and the streamed / inline data they point at) match the same fields
     taken from UnityPy's decode.

Reads only the game folder; writes reports and diffs under --out (default work/verify).
"""

import argparse
import collections
import os
import subprocess
import sys
import zlib

import UnityPy
from UnityPy.files import SerializedFile
from UnityPy.helpers import TypeTreeHelper

SKIP_EXT = (".resS", ".resource", ".dll", ".json", ".txt", ".config", ".info", ".bank", ".mp4", ".bytes",
            ".ogg", ".png", ".dat", ".exe", ".pdb")
BYTE_TYPES = ("SInt8", "UInt8", "char")
INT_TYPES = {"SInt8", "UInt8", "char", "short", "SInt16", "unsigned short", "UInt16", "int", "SInt32",
             "unsigned int", "UInt32", "Type*", "long long", "SInt64", "unsigned long long", "UInt64", "FileSize"}


# ---- canonical text, mirroring runtime/serialize/value.cpp ----

def q(s):
    if isinstance(s, str):
        b = s.encode("utf-8", "surrogateescape")
    else:
        b = bytes(s)
    out = ['"']
    for c in b:
        if 0x20 <= c < 0x7F and c not in (0x5C, 0x22):
            out.append(chr(c))
        else:
            out.append("\\x%02x" % c)
    out.append('"')
    return "".join(out)


def fl(v, double=False):
    if v != v:
        return "nan"
    if v in (float("inf"), float("-inf")):
        return "inf" if v > 0 else "-inf"
    return ("%.17g" if double else "%.9g") % v


def as_bytes(v):
    if isinstance(v, (bytes, bytearray, memoryview)):
        return bytes(v)
    if isinstance(v, str):
        return v.encode("utf-8", "surrogateescape")
    return bytes((x & 0xFF) for x in v)


def digest(b):
    return "%d:%08x" % (len(b), zlib.crc32(b) & 0xFFFFFFFF)


def canon(node, value, path, out):
    t = node.m_Type
    kids = node.m_Children
    if t == "bool":
        out.append(f"{path}={'true' if value else 'false'}")
    elif t in INT_TYPES:
        if isinstance(value, str):
            value = ord(value)
        if isinstance(value, bool):
            value = int(value)
        out.append(f"{path}={int(value)}")
    elif t == "float":
        out.append(f"{path}={fl(value)}")
    elif t == "double":
        out.append(f"{path}={fl(value, True)}")
    elif t == "string":
        out.append(f"{path}={q(value)}")
    elif t == "TypelessData":
        b = as_bytes(value)
        out.append(f"{path}=bytes:{len(b)}:{zlib.crc32(b) & 0xFFFFFFFF:08x}")
    elif kids and kids[0].m_Type == "Array":
        elem = kids[0].m_Children[1]
        if elem.m_Type in BYTE_TYPES:
            b = as_bytes(value)
            out.append(f"{path}=bytes:{len(b)}:{zlib.crc32(b) & 0xFFFFFFFF:08x}")
        else:
            out.append(f"{path}[]={len(value)}")
            for i, v in enumerate(value):
                canon(elem, v, f"{path}[{i}]", out)
    else:
        if isinstance(value, tuple) and len(kids) == 2:
            value = {kids[0].m_Name: value[0], kids[1].m_Name: value[1]}
        for c in kids:
            if c.m_Name not in value:
                continue  # nested ManagedReferencesRegistry (not read twice)
            canon(c, value[c.m_Name], f"{path}.{c.m_Name}" if path else c.m_Name, out)


# ---- typed fields, mirroring typed_lines() in hosts/dump/main.cpp ----

def pp(p):
    return f"{p['m_FileID']}:{p['m_PathID']}"


def vec(d, keys):
    return ",".join(fl(d[k]) for k in keys)


class Streams:
    def __init__(self, data_dir):
        self.data_dir = data_dir
        self.files = {}

    def read(self, path, offset, size):
        name = os.path.basename(path)
        f = self.files.get(name)
        if f is None:
            f = self.files[name] = open(os.path.join(self.data_dir, name), "rb")
        f.seek(offset)
        return f.read(size)

    def digest(self, path, offset, size):
        if not path or not size:
            return "none"
        b = self.read(path, offset, size)
        if len(b) != size:
            return "unreadable"
        return digest(b)


def header_consumed(obj, node):
    """Bytes UnityPy's pure-Python reader consumes with this node (for MonoBehaviour raw tails)."""
    obj.reset()
    start = obj.reader.Position
    TypeTreeHelper.read_typetree(node, obj.reader, as_dict=True, byte_size=None, check_read=False,
                                 assetsfile=obj.assets_file)
    return obj.reader.Position - start


def typed(obj, d, streams):
    c = obj.class_id
    L = []
    add = lambda k, v: L.append(f"{k}={v}")
    tf = lambda b: "true" if b else "false"
    if c == 1:
        add("components[]", len(d["m_Component"]))
        for i, cp in enumerate(d["m_Component"]):
            add(f"components[{i}]", pp(cp["component"]))
        add("layer", d["m_Layer"]); add("name", q(d["m_Name"])); add("tag", d["m_Tag"]); add("active", tf(d["m_IsActive"]))
    elif c == 4:
        add("game_object", pp(d["m_GameObject"]))
        add("local_rotation", vec(d["m_LocalRotation"], "xyzw"))
        add("local_position", vec(d["m_LocalPosition"], "xyz"))
        add("local_scale", vec(d["m_LocalScale"], "xyz"))
        add("children[]", len(d["m_Children"]))
        for i, ch in enumerate(d["m_Children"]):
            add(f"children[{i}]", pp(ch))
        add("father", pp(d["m_Father"]))
    elif c == 20:
        add("game_object", pp(d["m_GameObject"])); add("enabled", tf(d["m_Enabled"]))
        add("clear_flags", d["m_ClearFlags"])
        add("background_color", vec(d["m_BackGroundColor"], "rgba"))
        r = d["m_NormalizedViewPortRect"]
        add("viewport_rect", ",".join(fl(r[k]) for k in ("x", "y", "width", "height")))
        add("near_clip", fl(d["near clip plane"])); add("far_clip", fl(d["far clip plane"]))
        add("field_of_view", fl(d["field of view"])); add("orthographic", tf(d["orthographic"]))
        add("orthographic_size", fl(d["orthographic size"])); add("depth", fl(d["m_Depth"]))
        add("culling_mask", d["m_CullingMask"]["m_Bits"]); add("target_texture", pp(d["m_TargetTexture"]))
        add("target_display", d.get("m_TargetDisplay", 0))
    elif c == 114:
        add("game_object", pp(d["m_GameObject"])); add("enabled", tf(d["m_Enabled"]))
        add("script", pp(d["m_Script"])); add("name", q(d["m_Name"]))
        raw = obj.get_raw_data()
        add("raw", digest(raw[header_consumed(obj, obj._get_typetree_node()):]))
        try:
            s = obj.read(check_read=False).m_Script.read()
            add("script_class", q(f"{s.m_Namespace}.{s.m_ClassName}"))
        except Exception:
            pass
    elif c == 115:
        add("name", q(d["m_Name"])); add("execution_order", d["m_ExecutionOrder"])
        add("class_name", q(d["m_ClassName"])); add("namespace", q(d["m_Namespace"]))
        add("assembly_name", q(d["m_AssemblyName"]))
    elif c == 49:
        add("name", q(d["m_Name"])); add("bytes", digest(as_bytes(d["m_Script"])))
    elif c == 28:
        ts = d["m_TextureSettings"]
        add("name", q(d["m_Name"])); add("size", f"{d['m_Width']}x{d['m_Height']}")
        add("format", d["m_TextureFormat"]); add("mip_count", d["m_MipCount"])
        add("complete_image_size", d["m_CompleteImageSize"]); add("filter", ts["m_FilterMode"])
        add("wrap", f"{ts['m_WrapU']},{ts['m_WrapV']},{ts['m_WrapW']}")
        add("image_data", digest(as_bytes(d["image data"])))
        sd = d["m_StreamData"]
        add("stream", "none" if not sd["path"] or not sd["size"] else f"{q(sd['path'])}@{sd['offset']}+{sd['size']}")
        add("stream_data", streams.digest(sd["path"], sd["offset"], sd["size"]))
    elif c == 48:
        add("name", q(d["m_ParsedForm"]["m_Name"]))
    elif c == 21:
        sp = d["m_SavedProperties"]
        add("name", q(d["m_Name"])); add("shader", pp(d["m_Shader"]))
        add("custom_render_queue", d["m_CustomRenderQueue"])
        add("keywords[]", len(d["m_ValidKeywords"]))
        for i, k in enumerate(d["m_ValidKeywords"]):
            add(f"keywords[{i}]", q(k))
        for name, te in sp["m_TexEnvs"]:
            add(f"tex.{name}", f"{pp(te['m_Texture'])} {vec(te['m_Scale'], 'xy')} {vec(te['m_Offset'], 'xy')}")
        for name, v in sp.get("m_Ints", []):
            add(f"int.{name}", v)
        for name, v in sp["m_Floats"]:
            add(f"float.{name}", fl(v))
        for name, v in sp["m_Colors"]:
            add(f"color.{name}", vec(v, "rgba"))
    elif c == 43:
        add("name", q(d["m_Name"]))
    elif c == 83:
        r = d["m_Resource"]
        add("name", q(d["m_Name"])); add("load_type", d["m_LoadType"]); add("channels", d["m_Channels"])
        add("frequency", d["m_Frequency"]); add("bits_per_sample", d["m_BitsPerSample"])
        add("length", fl(d["m_Length"])); add("preload", tf(d["m_PreloadAudioData"]))
        add("compression_format", d["m_CompressionFormat"])
        add("resource", f"{q(r['m_Source'])}@{r['m_Offset']}+{r['m_Size']}")
        add("resource_data", streams.digest(r["m_Source"], r["m_Offset"], r["m_Size"]))
    elif c == 129:
        add("company_name", q(d["companyName"])); add("product_name", q(d["productName"]))
        add("default_screen", f"{d['defaultScreenWidth']}x{d['defaultScreenHeight']}")
    elif c == 5:
        ft = d["Fixed Timestep"]
        if isinstance(ft, dict):
            rate = ft["m_Rate"]
            value = ft["m_Count"] * rate["m_Denominator"] / rate["m_Numerator"] if rate["m_Numerator"] else 0.0
        else:
            value = ft
        add("fixed_timestep", "%.9g" % value)
        add("maximum_timestep", fl(d["Maximum Allowed Timestep"])); add("time_scale", fl(d["m_TimeScale"]))
    elif c == 47:
        lv = d["m_QualitySettings"]
        cur = d["m_CurrentQuality"]
        add("current_quality", cur); add("levels[]", len(lv))
        for i, l in enumerate(lv):
            add(f"levels[{i}]", f"{q(l['name'])} vsync {l['vSyncCount']}")
        add("vsync", lv[cur]["vSyncCount"] if 0 <= cur < len(lv) else 1)
    elif c == 13:
        ax = d["m_Axes"]
        add("axes[]", len(ax))
        for i, a in enumerate(ax):
            s = " ".join(q(a[k]) for k in ("m_Name", "descriptiveName", "descriptiveNegativeName", "negativeButton",
                                           "positiveButton", "altNegativeButton", "altPositiveButton"))
            s += f" {fl(a['gravity'])} {fl(a['dead'])} {fl(a['sensitivity'])} {int(a['snap'])}{int(a['invert'])}"
            s += f" {a['type']} {a['axis']} {a['joyNum']}"
            add(f"axes[{i}]", s)
    elif c == 141:
        add("scenes[]", len(d["scenes"]))
        for i, s in enumerate(d["scenes"]):
            add(f"scenes[{i}]", q(s))
        add("version", q(d.get("m_Version", "")))
    elif c == 147:
        add("container[]", len(d["m_Container"]))
        for i, (path, p) in enumerate(d["m_Container"]):
            add(f"container[{i}]", f"{q(path)} {pp(p)}")
    else:
        return None
    return L


BOUND = {1, 4, 20, 114, 115, 49, 28, 48, 21, 43, 83, 129, 5, 47, 13, 141, 147}


# ---- driver ----

def run_dump(dump, args):
    p = subprocess.run([dump] + args, capture_output=True)
    return p.stdout.decode("utf-8", "surrogateescape"), p.stderr.decode("utf-8", "replace")


def serialized_files(data_dir):
    out = []
    for root, _, names in os.walk(data_dir):
        for n in names:
            if n.endswith(SKIP_EXT):
                continue
            full = os.path.join(root, n)
            try:
                env = UnityPy.load(full)
            except Exception:
                continue
            if any(isinstance(f, SerializedFile) for f in env.files.values()):
                out.append(os.path.relpath(full, data_dir).replace(os.sep, "/"))
    return sorted(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("data_dir")
    ap.add_argument("--dump", default=os.path.join("build", "radical-dump.exe" if os.name == "nt" else "radical-dump"))
    ap.add_argument("--schemas", default=os.path.join("work", "typetrees"))
    ap.add_argument("--out", default=os.path.join("work", "verify"))
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)
    base = [args.data_dir, "--schemas", args.schemas]
    streams = Streams(args.data_dir)
    report = []
    say = lambda s: (print(s), report.append(s))
    totals = collections.Counter()
    walk_fail_reasons = collections.Counter()

    # 1. file set
    py_files = serialized_files(args.data_dir)
    listing, _ = run_dump(args.dump, base)
    # names can contain spaces ("Resources/unity default resources"): take everything before " format "
    ours = sorted(line.split(" format ")[0].strip() for line in listing.splitlines()
                  if " format " in line and not line.startswith(" "))
    say(f"files: UnityPy {len(py_files)}, radical-dump {len(ours)}, "
        f"{'same set' if py_files == ours else 'DIFFERENT: ' + str(set(py_files) ^ set(ours))}")

    for name in py_files:
        env = UnityPy.load(os.path.join(args.data_dir, name))
        sf = next(f for f in env.files.values() if isinstance(f, SerializedFile))
        objs = list(sf.objects.values())

        # 2. object table
        text, _ = run_dump(args.dump, base + ["--file", name])
        rows = []
        in_objs = False
        for line in text.splitlines():
            if line.startswith("objects ("):
                in_objs = True
                continue
            if in_objs and line.strip():
                parts = line.split()
                rows.append((int(parts[0]), int(parts[1]), int(parts[3]), int(parts[4])))
        want = [(o.path_id, o.class_id, o.byte_start, o.byte_size) for o in objs]
        table_ok = rows == want
        totals["objects"] += len(objs)
        totals["table_files_ok"] += table_ok

        # 3. generic walker
        text, err = run_dump(args.dump, base + ["--file", name, "--canon-hash"])
        ours_walk = {}
        for line in text.splitlines():
            if line.startswith("obj "):
                p = line.split(" ", 8)
                ours_walk[int(p[1])] = p
        walk_ok = walk_err = walk_mismatch = short_agree = short_disagree = 0
        diffs = []
        for o in objs:
            node = o._get_typetree_node()
            try:
                o.read_typetree(check_read=True)
                py_full = True
            except Exception:
                py_full = False
            value = o.read_typetree(check_read=False)
            lines = []
            canon(node, value, "", lines)
            blob = "".join(l + "\n" for l in lines).encode("utf-8", "surrogateescape")
            py_hash = "%08x" % (zlib.crc32(blob) & 0xFFFFFFFF)
            r = ours_walk.get(o.path_id)
            if r is None or r[3] == "error":
                walk_err += 1
                reason = r[8] if r is not None and len(r) > 8 else "missing from output"
                walk_fail_reasons[f"{name}: class {o.class_id}: {reason[:120]}"] += 1
                continue
            full = r[3] == "ok"
            if full == py_full:
                short_agree += 1
            else:
                short_disagree += 1
            if not full:
                totals[f"short class {o.class_id}"] += 1
            if r[7] == py_hash and int(r[6]) == len(lines):
                walk_ok += 1
            else:
                walk_mismatch += 1
                if len(diffs) < 5:
                    mine, _ = run_dump(args.dump, base + ["--file", name, "--object", str(o.path_id), "--canon"])
                    ml = mine.splitlines()
                    first = next((i for i, (a, b) in enumerate(zip(ml, lines)) if a != b), min(len(ml), len(lines)))
                    diffs.append(f"  {name} path {o.path_id} class {o.class_id}: first difference at line {first}: "
                                 f"ours {ml[first] if first < len(ml) else '<end>'!r} vs UnityPy "
                                 f"{lines[first] if first < len(lines) else '<end>'!r}")
        totals["walk_ok"] += walk_ok
        totals["walk_err"] += walk_err
        totals["walk_mismatch"] += walk_mismatch
        totals["consumed_agree"] += short_agree
        totals["consumed_disagree"] += short_disagree

        # 4. typed bindings
        text, err = run_dump(args.dump, base + ["--file", name, "--typed-canon"])
        ours_typed = collections.defaultdict(list)
        for line in text.splitlines():
            pid, _, rest = line.partition(" ")
            ours_typed[int(pid)].append(rest)
        typed_ok = typed_bad = 0
        tdiffs = []
        per_class = collections.Counter()
        for o in objs:
            if o.class_id not in BOUND:
                continue
            want_lines = typed(o, o.read_typetree(check_read=False), streams)
            got = ours_typed.get(o.path_id, [])
            if got == want_lines:
                typed_ok += 1
                per_class[o.class_id] += 1
            else:
                typed_bad += 1
                if len(tdiffs) < 5:
                    first = next((i for i, (a, b) in enumerate(zip(got, want_lines)) if a != b),
                                 min(len(got), len(want_lines)))
                    tdiffs.append(f"  {name} path {o.path_id} class {o.class_id}: ours "
                                  f"{got[first] if first < len(got) else '<end>'!r} vs UnityPy "
                                  f"{want_lines[first] if first < len(want_lines) else '<end>'!r}")
        totals["typed_ok"] += typed_ok
        totals["typed_bad"] += typed_bad
        for k, v in per_class.items():
            totals[f"typed class {k}"] += v
        warn_lines = sorted(set(l for l in err.splitlines() if l.startswith(("W ", "E "))))

        say(f"{name}: {len(objs)} objects; table {'ok' if table_ok else 'MISMATCH'}; walker {walk_ok} match, "
            f"{walk_mismatch} differ, {walk_err} fail; full-read agreement {short_agree}/{len(objs)}; "
            f"typed {typed_ok} match, {typed_bad} differ")
        for d in diffs + tdiffs:
            say(d)
        for w in warn_lines:
            say("  dump: " + w)

    say("")
    say(f"total: {totals['objects']} objects in {len(py_files)} files; object tables match in "
        f"{totals['table_files_ok']}/{len(py_files)} files")
    say(f"walker: {totals['walk_ok']} identical to UnityPy, {totals['walk_mismatch']} differ, {totals['walk_err']} fail; "
        f"consumed-all-bytes agrees with UnityPy for {totals['consumed_agree']}, disagrees for {totals['consumed_disagree']}")
    shorts = {k: v for k, v in totals.items() if k.startswith("short class")}
    if shorts:
        say(f"objects with bytes beyond the type tree (same in UnityPy): {shorts}")
    for k, v in walk_fail_reasons.items():
        say(f"  walk failure x{v}: {k}")
    say(f"typed: {totals['typed_ok']} identical, {totals['typed_bad']} differ; per class "
        + ", ".join(f"{k.split()[-1]}:{v}" for k, v in sorted(totals.items()) if k.startswith("typed class")))
    with open(os.path.join(args.out, "report.txt"), "w", encoding="utf-8") as f:
        f.write("\n".join(report) + "\n")
    bad = totals["walk_mismatch"] + totals["walk_err"] + totals["typed_bad"] + (len(py_files) - totals["table_files_ok"])
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
