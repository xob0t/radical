// Renderer.material / materials / sharedMaterial / sharedMaterials / GetMaterials / GetSharedMaterials
// with empty and null material slots across Renderer subclasses.
using System.Collections.Generic;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("renderer-materials")]
    public class RendererMaterialsProbe : Probe
    {
        public override int Frames { get { return 2; } }

        Material defaultMat;
        string defaultInstName;

        string Label(Material m)
        {
            if (m == null) return "null";
            if (m.name == defaultInstName) return "<default> (Instance)";
            return m.name;
        }

        string ArrayLabel(Material[] mats)
        {
            if (mats == null) return "null";
            var parts = new string[mats.Length];
            for (int i = 0; i < mats.Length; i++) parts[i] = Label(mats[i]);
            return "len=" + mats.Length + "[" + string.Join(",", parts) + "]";
        }

        string ListLabel(List<Material> mats)
        {
            var parts = new string[mats.Count];
            for (int i = 0; i < mats.Count; i++) parts[i] = Label(mats[i]);
            return "len=" + mats.Count + "[" + string.Join(",", parts) + "]";
        }

        void CheckSubclassNullSlot<T>(string tag) where T : Renderer
        {
            var go = new GameObject(tag);
            var r = go.AddComponent<T>();
            r.sharedMaterials = new Material[] { null };

            Conf.Begin("sub-" + tag);
            Conf.Add("sharedBefore", ArrayLabel(r.sharedMaterials));
            Conf.Add("shared0Before", Label(r.sharedMaterial));
            Material m0 = r.material;
            Material m0b = r.material;
            Material[] mats = r.materials;
            Conf.Add("mat0", Label(m0));
            Conf.Add("notDefaultAsset", Conf.B(m0 != null && m0 != defaultMat));
            Conf.Add("cached", Conf.B(m0 != null && m0 == m0b));
            Conf.Add("mats", ArrayLabel(mats));
            Conf.Add("same0", Conf.B(mats.Length == 1 && mats[0] == m0));
            Conf.Add("shared0After", Label(r.sharedMaterial));
            Conf.Add("shared0SameInst", Conf.B(r.sharedMaterial == m0));
            Conf.Add("sharedAfter", ArrayLabel(r.sharedMaterials));
            Conf.End();

            Destroy(go);
        }

        protected override void Step()
        {
            var primCube = GameObject.CreatePrimitive(PrimitiveType.Cube);
            defaultMat = primCube.GetComponent<MeshRenderer>().sharedMaterial;
            defaultInstName = defaultMat.name + " (Instance)";

            Shader s = Shader.Find("Sprites/Default");
            var testMat = new Material(s) { name = "TestMat" };
            var list = new List<Material>();

            // 1. Fresh MeshRenderer (starts with 1 null slot) and explicitly zero-length sharedMaterials.
            {
                var go = new GameObject("EmptyMR");
                var mr = go.AddComponent<MeshRenderer>();
                Conf.Begin("empty-mr");
                Conf.Add("initShared", ArrayLabel(mr.sharedMaterials));
                Conf.Add("initShared0", Label(mr.sharedMaterial));
                Conf.Add("initMats", ArrayLabel(mr.materials));
                Material m0 = mr.material;
                Conf.Add("mat0", Label(m0));
                Conf.Add("notDefaultAsset", Conf.B(m0 != null && m0 != defaultMat));
                Conf.Add("sameShader", Conf.B(m0 != null && m0.shader == defaultMat.shader));
                Conf.Add("afterMats", ArrayLabel(mr.materials));
                Conf.Add("afterShared", ArrayLabel(mr.sharedMaterials));

                mr.sharedMaterials = new Material[0];
                Conf.Add("zeroShared", ArrayLabel(mr.sharedMaterials));
                Conf.Add("zeroShared0", Label(mr.sharedMaterial));
                Conf.Add("zeroMats", ArrayLabel(mr.materials));
                Material mz = mr.material;
                Conf.Add("zeroMat0", Label(mz));
                Conf.Add("zeroAfterMats", ArrayLabel(mr.materials));
                Conf.Add("zeroAfterShared", ArrayLabel(mr.sharedMaterials));
                Conf.End();
                Destroy(go);
            }

            // 2. MeshRenderer with [null]: single-slot null, repeat caching, GetSharedMaterials/GetMaterials, reset.
            {
                var go = new GameObject("NullSingle");
                var mr = go.AddComponent<MeshRenderer>();
                mr.sharedMaterials = new Material[] { null };

                list.Clear();
                mr.GetSharedMaterials(list);

                Conf.Begin("null-single");
                Conf.Add("sharedBefore", ArrayLabel(mr.sharedMaterials));
                Conf.Add("shared0Before", Label(mr.sharedMaterial));
                Conf.Add("getSharedBefore", ListLabel(list));

                Material m0 = mr.material;
                Material m0b = mr.material;
                Material[] mats = mr.materials;
                list.Clear();
                mr.GetMaterials(list);

                Conf.Add("mat0", Label(m0));
                Conf.Add("cached", Conf.B(m0 != null && m0 == m0b));
                Conf.Add("mats", ArrayLabel(mats));
                Conf.Add("matsSame0", Conf.B(mats.Length == 1 && mats[0] == m0));
                Conf.Add("getMats", ListLabel(list));
                Conf.Add("getMatsSame0", Conf.B(list.Count == 1 && list[0] == m0));
                Conf.Add("shared0After", Label(mr.sharedMaterial));
                Conf.Add("shared0IsInst", Conf.B(mr.sharedMaterial == m0));
                Conf.Add("sharedAfter", ArrayLabel(mr.sharedMaterials));

                mr.sharedMaterial = null;
                Conf.Add("afterResetShared0", Label(mr.sharedMaterial));
                Material m0c = mr.material;
                Conf.Add("afterResetMat0", Label(m0c));
                Conf.Add("afterResetFresh", Conf.B(m0c != null && m0c != m0));
                Conf.End();
                Destroy(go);
            }

            // 3. MeshRenderer with [TestMat, null]: slot 1 null.
            {
                var go = new GameObject("MatNull");
                var mr = go.AddComponent<MeshRenderer>();
                mr.sharedMaterials = new Material[] { testMat, null };

                Conf.Begin("mat-null");
                Conf.Add("sharedBefore", ArrayLabel(mr.sharedMaterials));
                Material[] mats = mr.materials;
                Material[] mats2 = mr.materials;
                Conf.Add("mats", ArrayLabel(mats));
                Conf.Add("diff0", Conf.B(mats.Length == 2 && mats[0] != null && mats[0] != testMat));
                Conf.Add("nonNull1", Conf.B(mats.Length == 2 && mats[1] != null));
                Conf.Add("cached0", Conf.B(mats2.Length == 2 && mats2[0] == mats[0]));
                Conf.Add("cached1", Conf.B(mats2.Length == 2 && mats2[1] == mats[1]));
                Conf.Add("singleSame0", Conf.B(mr.material == mats[0]));
                Conf.Add("sharedAfter", ArrayLabel(mr.sharedMaterials));
                Conf.Add("sharedSame0", Conf.B(mr.sharedMaterials[0] == mats[0]));
                Conf.Add("sharedSame1", Conf.B(mr.sharedMaterials[1] == mats[1]));
                Conf.End();
                Destroy(go);
            }

            // 4. MeshRenderer with [null, TestMat]: slot 0 null, slot 1 non-null.
            {
                var go = new GameObject("NullMat");
                var mr = go.AddComponent<MeshRenderer>();
                mr.sharedMaterials = new Material[] { null, testMat };

                Conf.Begin("null-mat");
                Conf.Add("sharedBefore", ArrayLabel(mr.sharedMaterials));
                Material m0 = mr.material;
                Conf.Add("mat0", Label(m0));
                Conf.Add("sharedAfterMat0", ArrayLabel(mr.sharedMaterials));
                Conf.Add("shared1StillOrig", Conf.B(mr.sharedMaterials.Length == 2 && mr.sharedMaterials[1] == testMat));
                Material[] mats = mr.materials;
                Conf.Add("mats", ArrayLabel(mats));
                Conf.Add("same0", Conf.B(mats.Length == 2 && mats[0] == m0));
                Conf.Add("diff1", Conf.B(mats.Length == 2 && mats[1] != null && mats[1] != testMat));
                Conf.End();
                Destroy(go);
            }

            // 5. MeshRenderer with [null, null]: two independent instances.
            {
                var go = new GameObject("NullNull");
                var mr = go.AddComponent<MeshRenderer>();
                mr.sharedMaterials = new Material[] { null, null };

                Conf.Begin("null-null");
                Conf.Add("sharedBefore", ArrayLabel(mr.sharedMaterials));
                Material[] mats = mr.materials;
                Conf.Add("mats", ArrayLabel(mats));
                Conf.Add("distinct", Conf.B(mats.Length == 2 && mats[0] != null && mats[1] != null && mats[0] != mats[1]));
                Conf.End();
                Destroy(go);
            }

            // 6. ParticleSystemRenderer with [TestMat, null] + GetMaterials / GetSharedMaterials path.
            {
                var go = new GameObject("PsrMatNull");
                go.AddComponent<ParticleSystem>();
                // Unity adds ParticleSystemRenderer via [RequireComponent]; Radical's AddComponent doesn't
                // apply engine-type RequireComponent yet, so add it when missing (not part of what is checked).
                var pr = go.GetComponent<ParticleSystemRenderer>();
                if (pr == null) pr = go.AddComponent<ParticleSystemRenderer>();
                pr.sharedMaterials = new Material[] { testMat, null };

                list.Clear();
                pr.GetSharedMaterials(list);

                Conf.Begin("psr-mat-null");
                Conf.Add("sharedBefore", ArrayLabel(pr.sharedMaterials));
                Conf.Add("getSharedBefore", ListLabel(list));

                list.Clear();
                pr.GetMaterials(list);
                Conf.Add("getMats", ListLabel(list));

                Material[] mats = pr.materials;
                Conf.Add("mats", ArrayLabel(mats));
                Conf.Add("same0", Conf.B(list.Count == 2 && mats.Length == 2 && mats[0] == list[0]));
                Conf.Add("same1", Conf.B(list.Count == 2 && mats.Length == 2 && mats[1] == list[1]));
                Conf.Add("sharedAfter", ArrayLabel(pr.sharedMaterials));
                Conf.End();
                Destroy(go);
            }

            // 7. Sibling Renderer subclasses with [null].
            CheckSubclassNullSlot<ParticleSystemRenderer>("psr");
            CheckSubclassNullSlot<SpriteRenderer>("sprite");
            CheckSubclassNullSlot<LineRenderer>("line");
            CheckSubclassNullSlot<TrailRenderer>("trail");
            CheckSubclassNullSlot<SkinnedMeshRenderer>("skinned");

            Destroy(testMat);
            Destroy(primCube);
            Finish();
        }
    }
}
