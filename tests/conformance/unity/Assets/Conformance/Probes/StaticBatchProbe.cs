using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("staticbatch")]
    public class StaticBatchProbe : Probe
    {
        protected override void Step()
        {
            foreach (MeshRenderer r in GetComponentsInChildren<MeshRenderer>())
            {
                Conf.Begin(r.gameObject.name);
                Conf.Add("batched", Conf.B(r.isPartOfStaticBatch));
                Conf.Add("matrixX", Conf.F(r.localToWorldMatrix.m03));
                Conf.Add("localX", Conf.F(r.localBounds.center.x));
                Conf.Add("worldX", Conf.F(r.bounds.center.x));
                Conf.Add("extentX", Conf.F(r.bounds.extents.x));
                Conf.End();
            }
            Finish();
        }
    }
}
