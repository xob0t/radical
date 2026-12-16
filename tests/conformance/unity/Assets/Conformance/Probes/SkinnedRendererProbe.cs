using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("skinned-renderer")]
    public class SkinnedRendererProbe : Probe
    {
        SkinnedMeshRenderer copy;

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
