using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("hide-flags")]
    public class HideFlagsProbe : Probe
    {
        public override int Frames { get { return 60; } }
        AsyncOperation sweep;
        int passes;

        // Only names survive across frames. Keeping a Mesh field here would root it independently of its flags.
        const string Kept = "HideFlagsProbe.Kept";
        const string Other = "HideFlagsProbe.Other";

        static Mesh FindMesh(string name)
        {
            foreach (var mesh in Resources.FindObjectsOfTypeAll<Mesh>())
                if (mesh.name == name) return mesh;
            return null;
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                var kept = new Mesh { name = Kept };
                var other = new Mesh { name = Other };
                Conf.Begin("created");
                Conf.Add("default", (int)kept.hideFlags);
                kept.hideFlags = HideFlags.HideAndDontSave;
                other.hideFlags = HideFlags.HideInHierarchy;
                Conf.Add("kept", (int)kept.hideFlags);
                Conf.Add("other", (int)other.hideFlags);
                Conf.End();
                return;
            }
            if (sweep == null)
            {
                sweep = Resources.UnloadUnusedAssets();
                return;
            }
            if (!sweep.isDone) return;

            var found = FindMesh(Kept);
            Conf.Begin("sweep");
            Conf.Add("kept", Conf.B(found != null));
            Conf.Add("other", Conf.B(FindMesh(Other) != null));
            if (++passes == 1 && found != null)
            {
                found.hideFlags &= ~HideFlags.DontUnloadUnusedAsset;
                Conf.Add("remaining", (int)found.hideFlags);
                sweep = null;
            }
            else Finish();
            Conf.End();
        }
    }
}
