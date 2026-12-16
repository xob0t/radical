using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class SkinnedRendererSetup
    {
        [ProbeSetup]
        static void Setup(SkinnedRendererProbe probe)
        {
            var rig = Child(probe.transform, "Rig");
            var joint = Child(rig.transform, "Joint").transform;
            var mesh = new Mesh { name = "Triangle" };
            mesh.vertices = new[] { Vector3.zero, Vector3.right, Vector3.up };
            mesh.triangles = new[] { 0, 1, 2 };
            mesh.bindposes = new[] { Matrix4x4.identity, Matrix4x4.identity };
            var a = new BoneWeight { weight0 = 1 };
            var b = new BoneWeight { weight0 = 1, boneIndex0 = 1 };
            var both = new BoneWeight { weight0 = 0.5f, weight1 = 0.5f, boneIndex1 = 1 };
            mesh.boneWeights = new[] { a, b, both };
            Save(mesh, "SkinnedTriangle.asset");
            var mat = new Material(Shader.Find("Sprites/Default"));
            Save(mat, "SkinnedTriangle.mat");
            var skin = rig.AddComponent<SkinnedMeshRenderer>();
            skin.enabled = false;
            skin.sharedMaterial = mat;
            skin.sharedMesh = mesh;
            skin.rootBone = rig.transform;
            skin.bones = new[] { joint, rig.transform };
            skin.localBounds = new Bounds(new Vector3(1, 2, 3), new Vector3(4, 6, 8));
            var dynamicSkin = Object.Instantiate(skin, probe.transform);
            dynamicSkin.updateWhenOffscreen = true;
        }
    }
}
