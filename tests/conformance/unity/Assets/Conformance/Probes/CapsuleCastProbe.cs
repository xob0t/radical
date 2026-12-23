// Physics.CapsuleCast (PhysicsScene.Query_CapsuleCast_Injected): upright, horizontal,
// tilted, degenerate p1==p2, QueryTriggerInteraction, layer masks, initial overlap, and misses.
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-capsule-cast")]
    public class CapsuleCastProbe : Probe
    {
        public override int Frames { get { return 2; } }

        static void Cast(string label, Vector3 p1, Vector3 p2, float radius, Vector3 dir, float dist,
                         int mask, QueryTriggerInteraction qti)
        {
            RaycastHit hit;
            bool ok = Physics.CapsuleCast(p1, p2, radius, dir, out hit, dist, mask, qti);
            Conf.Begin("cap");
            Conf.Add("label", label);
            Conf.Add("hit", Conf.B(ok));
            Conf.Add("col", ok && hit.collider != null ? hit.collider.name : "none");
            Conf.Add("dist", Conf.P(hit.distance));
            Conf.Add("pt", Conf.P(hit.point.x) + "," + Conf.P(hit.point.y) + "," + Conf.P(hit.point.z));
            Conf.Add("n", Conf.P(hit.normal.x) + "," + Conf.P(hit.normal.y) + "," + Conf.P(hit.normal.z));
            Conf.End();
        }

        protected override void Step()
        {
            var wall = new GameObject("Wall");
            wall.transform.position = new Vector3(5, 0, 0);
            wall.AddComponent<BoxCollider>().size = new Vector3(1, 4, 4);

            var trig = new GameObject("TriggerWall");
            trig.transform.position = new Vector3(2.5f, 0, 0);
            var tc = trig.AddComponent<BoxCollider>();
            tc.size = new Vector3(1, 4, 4);
            tc.isTrigger = true;

            var layerBox = new GameObject("LayerBox");
            layerBox.layer = 8;
            layerBox.transform.position = new Vector3(3.5f, 0, 0);
            layerBox.AddComponent<BoxCollider>().size = new Vector3(1, 4, 4);

            Physics.SyncTransforms();

            int allLayers = ~0;
            int layer0 = 1 << 0;
            int layer8 = 1 << 8;

            Cast("upright-ignore", new Vector3(0, -0.5f, 0), new Vector3(0, 0.5f, 0), 0.5f,
                 Vector3.right, 10f, layer0, QueryTriggerInteraction.Ignore);
            Cast("upright-collide", new Vector3(0, -0.5f, 0), new Vector3(0, 0.5f, 0), 0.5f,
                 Vector3.right, 10f, layer0, QueryTriggerInteraction.Collide);
            Cast("horiz-z", new Vector3(0, 0, -1f), new Vector3(0, 0, 1f), 0.5f,
                 Vector3.right, 10f, layer0, QueryTriggerInteraction.Ignore);
            Cast("tilted", new Vector3(0, -0.5f, -0.5f), new Vector3(0.5f, 0.5f, 0.5f), 0.25f,
                 Vector3.right, 10f, layer0, QueryTriggerInteraction.Ignore);
            Cast("layer8", new Vector3(0, -0.5f, 0), new Vector3(0, 0.5f, 0), 0.5f,
                 Vector3.right, 10f, layer8, QueryTriggerInteraction.Ignore);
            Cast("degenerate", new Vector3(0, 0, 0), new Vector3(0, 0, 0), 0.5f,
                 Vector3.right, 10f, layer0, QueryTriggerInteraction.Ignore);
            Cast("initial-overlap", new Vector3(2.5f, -0.5f, 0), new Vector3(2.5f, 0.5f, 0), 0.5f,
                 Vector3.right, 10f, layer0, QueryTriggerInteraction.Collide);
            Cast("miss-short", new Vector3(0, -0.5f, 0), new Vector3(0, 0.5f, 0), 0.5f,
                 Vector3.right, 2f, layer0, QueryTriggerInteraction.Ignore);
            Cast("miss-dir", new Vector3(0, -0.5f, 0), new Vector3(0, 0.5f, 0), 0.5f,
                 Vector3.left, 10f, allLayers, QueryTriggerInteraction.Collide);

            Destroy(wall);
            Destroy(trig);
            Destroy(layerBox);
            Finish();
        }
    }
}
