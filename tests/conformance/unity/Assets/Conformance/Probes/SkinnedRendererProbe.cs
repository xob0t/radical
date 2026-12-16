using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("skinned-renderer")]
    public class SkinnedRendererProbe : Probe
    {
        SkinnedMeshRenderer copy;

        static void Bounds(string label, SkinnedMeshRenderer skin)
        {
            var local = skin.localBounds;
            var world = skin.bounds;
            Conf.Line(label + " " + Conf.B(skin.updateWhenOffscreen) + " " + Conf.V(local.center)
                      + " " + Conf.V(local.extents) + " " + Conf.V(world.center) + " " + Conf.V(world.extents));
        }

        void Offscreen()
        {
            if (Frame == 0)
            {
                var skin = transform.GetChild(1).GetComponent<SkinnedMeshRenderer>();
                Bounds("scene", skin);
                copy = Instantiate(skin);
                copy.transform.position = new Vector3(100, 0, 0);
                copy.bones[0].localPosition = new Vector3(4, 2, 0);
                Bounds("disabled", copy);
                copy.enabled = true;
            }
            if (Frame == 1)
            {
                copy.bones[0].localPosition = new Vector3(-6, 0, 0);
                Bounds("moved", copy);
            }
            if (Frame == 2)
            {
                Bounds("before", copy);
                copy.updateWhenOffscreen = false;
                copy.bones[0].localPosition = new Vector3(8, 0, 0);
                Bounds("off", copy);
            }
            if (Frame == 3)
            {
                Bounds("fixed", copy);
                copy.updateWhenOffscreen = true;
                Bounds("on", copy);
                Finish();
            }
        }

        static void Check(string label, SkinnedMeshRenderer skin)
        {
            Renderer renderer = skin.GetComponent<Renderer>();
            Material[] materials = renderer.sharedMaterials;
            Transform[] bones = skin.bones;
            Conf.Begin(label);
            Conf.Add("renderer", Conf.B(renderer == skin && !renderer.enabled));
            Conf.Add("material", Conf.B(materials.Length == 1 && materials[0] != null));
            Conf.Add("mesh", Conf.B(skin.sharedMesh != null));
            Conf.Add("root", Conf.B(skin.rootBone == skin.transform));
            Conf.Add("bones", Conf.B(bones.Length == 2 && bones[0] == skin.transform.GetChild(0)
                                     && bones[1] == skin.transform));
            Conf.End();
        }

        protected override void Step()
        {
            if (Conf.Case == "offscreen") { Offscreen(); return; }
            if (Frame == 1)
            {
                Conf.Line("moved " + Conf.V(copy.bounds.center));
                Finish();
                return;
            }
            if (Frame != 0) return;
            var skin = transform.GetChild(0).GetComponent<SkinnedMeshRenderer>();
            Check("scene", skin);
            copy = Instantiate(skin);
            Check("clone", copy);
            Conf.Line("shared " + Conf.B(copy.sharedMesh == skin.sharedMesh
                                       && copy.sharedMaterial == skin.sharedMaterial));
            copy.enabled = true;
            copy.rootBone = copy.transform.GetChild(0);
            copy.rootBone.position = new Vector3(5, 0, 0);
            Conf.Line("bounds " + Conf.V(copy.localBounds.center) + " " + Conf.V(copy.bounds.extents)
                      + " " + Conf.V(copy.bounds.center));
            copy.rootBone.position = new Vector3(0, -3, 0);
            var added = new GameObject().AddComponent<SkinnedMeshRenderer>();
            added.enabled = false;
            Conf.Line("empty " + Conf.B(added.bones.Length == 0 && added.sharedMesh == null && added.rootBone == null));
            added.sharedMesh = skin.sharedMesh;
            added.rootBone = transform;
            var refs = new[] { transform, null };
            added.bones = refs;
            refs[0] = null;
            added.bones[1] = transform;
            Transform[] result = added.bones;
            Conf.Line("assigned " + Conf.B(added.sharedMesh == skin.sharedMesh && added.rootBone == transform
                                         && result.Length == 2 && result[0] == transform && result[1] == null));
        }
    }
}
