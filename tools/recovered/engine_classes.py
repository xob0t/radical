"""The UnityEngine classes of the native objects a game's data holds, for dn2cpp to keep.

Radical makes a native object for each engine object in the data (a ParticleSystemRenderer, a Light, a Canvas) and
gives it the managed class assets::engine_class finds for its class ID (runtime/assets/assets.cpp,
engine_class_spec). dn2cpp emits a class only when something reaches it, and a game's IL needn't name the classes of
its own objects: Mother Russia Bleeds asks a particle system's GameObject for GetComponent<Renderer>() and never names
ParticleSystemRenderer. Without the class, the object has no managed side: GetComponent and FindObjectsOfType don't
see it, and the scripts that use it throw NullReferenceException.

This lists them from the class table of every serialized file's metadata (only the headers are read), as full
managed names, for RadicalDn2Cpp's --engine-classes. ENGINE_CLASSES mirrors engine_class_spec; the test
(tests/recovered/test_engine_classes.py) holds the two equal.

    python -I engine_classes.py <Data folder>
"""
from concurrent.futures import ThreadPoolExecutor
import os
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import unityfs  # noqa: E402

# class ID -> managed full name, as runtime/assets/assets.cpp's engine_class_spec.
ENGINE_CLASSES = {
    1: "UnityEngine.GameObject", 2: "UnityEngine.Component", 4: "UnityEngine.Transform", 8: "UnityEngine.Behaviour",
    20: "UnityEngine.Camera", 21: "UnityEngine.Material", 23: "UnityEngine.MeshRenderer",
    1971053207: "UnityEngine.U2D.SpriteShapeRenderer", 25: "UnityEngine.Renderer", 27: "UnityEngine.Texture",
    28: "UnityEngine.Texture2D", 33: "UnityEngine.MeshFilter", 43: "UnityEngine.Mesh", 47: "UnityEngine.QualitySettings",
    48: "UnityEngine.Shader", 49: "UnityEngine.TextAsset", 50: "UnityEngine.Rigidbody2D", 53: "UnityEngine.Collider2D",
    54: "UnityEngine.Rigidbody",
    58: "UnityEngine.CircleCollider2D", 60: "UnityEngine.PolygonCollider2D", 61: "UnityEngine.BoxCollider2D",
    62: "UnityEngine.PhysicsMaterial2D", 64: "UnityEngine.MeshCollider",
    65: "UnityEngine.BoxCollider", 66: "UnityEngine.CompositeCollider2D",
    68: "UnityEngine.EdgeCollider2D", 70: "UnityEngine.CapsuleCollider2D", 72: "UnityEngine.ComputeShader",
    74: "UnityEngine.AnimationClip", 75: "UnityEngine.ConstantForce",
    81: "UnityEngine.AudioListener", 82: "UnityEngine.AudioSource",
    83: "UnityEngine.AudioClip", 84: "UnityEngine.RenderTexture", 89: "UnityEngine.Cubemap", 90: "UnityEngine.Avatar",
    91: "UnityEngine.RuntimeAnimatorController", 95: "UnityEngine.Animator", 96: "UnityEngine.TrailRenderer",
    104: "UnityEngine.RenderSettings", 108: "UnityEngine.Light", 111: "UnityEngine.Animation",
    114: "UnityEngine.MonoBehaviour",
    115: "UnityEngine.MonoScript", 117: "UnityEngine.Texture3D", 120: "UnityEngine.LineRenderer", 128: "UnityEngine.Font",
    134: "UnityEngine.PhysicsMaterial", 135: "UnityEngine.SphereCollider",
    136: "UnityEngine.CapsuleCollider", 137: "UnityEngine.SkinnedMeshRenderer", 142: "UnityEngine.AssetBundle",
    143: "UnityEngine.CharacterController",
    144: "UnityEngine.CharacterJoint",
    165: "UnityEngine.AudioHighPassFilter", 169: "UnityEngine.AudioLowPassFilter",
    167: "UnityEngine.AudioReverbZone",
    170: "UnityEngine.AudioDistortionFilter",
    157: "UnityEngine.LightmapSettings", 198: "UnityEngine.ParticleSystem", 199: "UnityEngine.ParticleSystemRenderer",
    195: "UnityEngine.AI.NavMeshAgent",
    208: "UnityEngine.AI.NavMeshObstacle",
    210: "UnityEngine.Rendering.SortingGroup", 212: "UnityEngine.SpriteRenderer", 213: "UnityEngine.Sprite",
    221: "UnityEngine.AnimatorOverrideController", 222: "UnityEngine.CanvasRenderer", 223: "UnityEngine.Canvas",
    224: "UnityEngine.RectTransform", 225: "UnityEngine.CanvasGroup", 241: "UnityEngine.Audio.AudioMixer",
    231: "UnityEngine.SpringJoint2D", 243: "UnityEngine.Audio.AudioMixerGroup",
    245: "UnityEngine.Audio.AudioMixerSnapshot", 251: "UnityEngine.PlatformEffector2D",
    319: "UnityEngine.AvatarMask", 320: "UnityEngine.Playables.PlayableDirector", 328: "UnityEngine.Video.VideoPlayer",
    329: "UnityEngine.Video.VideoClip", 331: "UnityEngine.SpriteMask", 156049354: "UnityEngine.Grid",
    483693784: "UnityEngine.Tilemaps.TilemapRenderer", 1839735485: "UnityEngine.Tilemaps.Tilemap",
}


class Unreadable(Exception):
    pass


def _class_ids_from_reader(name, read_slice):
    """The class IDs in a serialized file's type table, reading only the header and metadata."""
    head = read_slice(0, 48)
    if len(head) < 20:
        raise Unreadable(f"{name}: too small")
    version = struct.unpack_from(">I", head, 8)[0]
    if not 14 <= version <= 23:
        raise Unreadable(f"{name}: format {version}")
    if version >= 22:
        if len(head) < 48:
            raise Unreadable(f"{name}: truncated format-22 header")
        meta_size = struct.unpack_from(">I", head, 20)[0]
        start = 48
    else:
        meta_size = struct.unpack_from(">I", head, 0)[0]
        start = 20
    if head[16] != 0:
        raise Unreadable(f"{name}: big-endian metadata")
    if meta_size > (256 << 20):
        raise Unreadable(f"{name}: metadata size {meta_size} out of range")
    d = read_slice(start, meta_size + 64)
    p = d.index(b"\0") + 1 + 4  # Unity version, platform
    type_trees = d[p] != 0
    p += 1
    (count,) = struct.unpack_from("<i", d, p)
    p += 4
    out = []
    for _ in range(count):
        cid, p = type_entry(d, p, version, type_trees)
        out.append(cid)
    return out


def class_ids(path):
    """The class IDs in a serialized file's type table, from its metadata alone."""
    with open(path, "rb") as f:
        def _read(off, size):
            f.seek(off)
            return f.read(size)
        return _class_ids_from_reader(path, _read)


def type_entry(d, p, version, type_trees):
    """(class ID, offset after it) of the type-table entry at d[p], as the file's format lays it out: the stripped flag
    from format 16, the script type index from 17. A script's type is class 114 from format 16; before it, a negative
    ID (one per script), reported as 114."""
    (cid,) = struct.unpack_from("<i", d, p)
    p += 4
    if version >= 16:
        p += 1  # stripped
    if version >= 17:
        p += 2  # script type index
    if (version >= 16 and cid == 114) or (version < 16 and cid < 0):
        p += 16  # script ID
    p += 16  # old type hash
    if type_trees:
        nodes, strings = struct.unpack_from("<ii", d, p)
        if nodes < 0 or strings < 0:
            raise Unreadable("negative type tree counts")
        p += 8 + nodes * (32 if version >= 19 else 24) + strings
        if version >= 21:
            (deps,) = struct.unpack_from("<i", d, p)
            if deps < 0:
                raise Unreadable("negative type dependencies count")
            p += 4 + 4 * deps
    return (114 if cid < 0 else cid), p


def serialized_files(data_dir):
    out = []
    for p in sorted(Path(data_dir).iterdir()):
        if not p.is_file():
            continue
        if unityfs.is_serialized_name(p.name):
            out.append(p)
    return out


def _scan_streaming_bundle(data_dir, bundle_path):
    """Scan a single UnityFS AssetBundle's serialized headers; closes its FD before returning."""
    rel = bundle_path.relative_to(data_dir).as_posix()
    local_ids = set()
    local_unreadable = []
    try:
        with unityfs.UnityFS(bundle_path) as fs:
            for entry in fs.serialized_entries():
                label = f"{rel}:{entry.path}"
                try:
                    local_ids.update(_class_ids_from_reader(
                        label, lambda off, size, _e=entry: fs.read_slice(_e, off, size)))
                except (Unreadable, unityfs.UnityFSError, struct.error, ValueError, IndexError) as e:
                    local_unreadable.append((label, str(e)))
    except (unityfs.UnityFSError, OSError, struct.error, ValueError) as e:
        local_unreadable.append((rel, str(e)))
    return local_ids, local_unreadable


def scan(data_dir):
    """(sorted managed names of the engine classes in the data, [(file, why) for files that couldn't be read])."""
    data_dir = Path(data_dir)
    ids, unreadable = set(), []
    seen = set()
    for f in serialized_files(data_dir):
        seen.add(f.name.lower())
        try:
            ids.update(class_ids(f))
        except (Unreadable, struct.error, ValueError, IndexError) as e:
            unreadable.append((f.name, str(e)))
    bundle = unityfs.find_loose_file(data_dir, "data.unity3d")
    if bundle is not None:
        try:
            with unityfs.UnityFS(bundle) as fs:
                for entry in fs.serialized_entries():
                    norm = unityfs.normalize_path(entry.path)
                    if norm in seen:
                        continue
                    seen.add(norm)
                    loose = unityfs.find_loose_file(data_dir, entry.path)
                    try:
                        if loose is not None:
                            ids.update(class_ids(loose))
                        else:
                            ids.update(_class_ids_from_reader(
                                entry.path, lambda off, size, _e=entry: fs.read_slice(_e, off, size)))
                    except (Unreadable, unityfs.UnityFSError, struct.error, ValueError, IndexError) as e:
                        unreadable.append((entry.path, str(e)))
        except (unityfs.UnityFSError, OSError, struct.error, ValueError) as e:
            unreadable.append((bundle.name, str(e)))
    bundles = unityfs.streaming_bundles(data_dir)
    if len(bundles) >= 4:
        workers = min(8, os.cpu_count() or 4)
        with ThreadPoolExecutor(max_workers=workers) as ex:
            results = list(ex.map(lambda b: _scan_streaming_bundle(data_dir, b), bundles))
    else:
        results = [_scan_streaming_bundle(data_dir, b) for b in bundles]
    for local_ids, local_unreadable in results:
        ids.update(local_ids)
        unreadable.extend(local_unreadable)
    return sorted(ENGINE_CLASSES[i] for i in ids if i in ENGINE_CLASSES), unreadable


def write_list(names, path):
    Path(path).write_text("".join(n + "\n" for n in names), encoding="utf-8")


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    names, unreadable = scan(sys.argv[1])
    for n in names:
        print(n)
    for f, why in unreadable:
        print(f"unreadable: {f}: {why}", file=sys.stderr)


if __name__ == "__main__":
    main()
