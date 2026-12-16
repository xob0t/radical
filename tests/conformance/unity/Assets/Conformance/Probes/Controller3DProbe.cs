using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-controller")]
    public class Controller3DProbe : Probe
    {
        const int Mask = 1 << 8;
        CharacterController c;
        readonly Vector3 target = Vector3.forward * 4;

        static bool Visible(Vector3 center, int mask)
        {
            return Physics.Raycast(center - Vector3.right * 3, Vector3.right, 6, mask, QueryTriggerInteraction.Ignore);
        }

        void Positions(string label)
        {
            Conf.Line(label + " old " + Conf.B(Visible(Vector3.zero, Mask)) + " new " +
                      Conf.B(Visible(target, Mask)) + " other " + Conf.B(Visible(target, ~Mask)));
        }

        void Surface(Vector3 center)
        {
            RaycastHit hit;
            bool side = Physics.Raycast(center - 3 * Vector3.right, Vector3.right, out hit, 6, Mask);
            Conf.Line("side " + Conf.B(side && hit.collider == c) + " " + Conf.P(hit.distance));
            bool top = Physics.Raycast(center + 3 * Vector3.up, Vector3.down, out hit, 6, Mask);
            Conf.Line("top " + Conf.B(top && hit.collider == c) + " " + Conf.P(hit.distance));
        }

        protected override void Step()
        {
            if (Frame == 1)
            {
                Positions("stepped");
                Surface(target);
                var hits = Physics.RaycastAll(target - 3 * Vector3.right, Vector3.right, 6, Mask);
                var nearby = Physics.OverlapSphere(target + 1.55f * Vector3.up, 0.01f, Mask);
                Conf.Line("all " + hits.Length + " " + Conf.B(hits.Length == 1 && hits[0].collider == c) +
                          " cap " + nearby.Length + " " + Conf.B(nearby.Length == 1 && nearby[0] == c));
                c.enabled = false;
                Conf.Line("disabled " + Conf.B(Visible(target, Mask)));
                c.enabled = true;
                Conf.Line("enabled " + Conf.B(Visible(target, Mask)));
                Object.DestroyImmediate(c);
                Conf.Line("destroyed " + Conf.B(Visible(target, Mask)));
                Finish();
                return;
            }
            if (Frame != 0) return;
            var go = new GameObject("Controller");
            go.layer = 8;
            c = go.AddComponent<CharacterController>();
            Physics.SyncTransforms();
            Surface(Vector3.zero);
            c.height = 4;
            c.radius = 0.75f;
            Physics.SyncTransforms();
            Surface(Vector3.zero);
            var x = Vector3.right;
            var start = -3 * x;
            RaycastHit hit;
            bool sweep = Physics.SphereCast(start, 0.25f, x, out hit, 6, Mask);
            Conf.Line("sweep " + Conf.B(sweep && hit.collider == c) + " " + Conf.P(hit.distance));
            var zero = Vector3.zero;
            Conf.Line("inside " + Conf.B(Physics.Raycast(zero, x, 6, Mask)) + " " +
                      Conf.B(Physics.SphereCast(zero, 0.25f, x, out hit, 6, Mask)));
            c.Move(target);
            Positions("moved");
            Physics.SyncTransforms();
            Positions("synced");
        }
    }
}
