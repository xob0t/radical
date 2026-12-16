using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("transform-axes")]
    public class TransformAxesProbe : Probe
    {
        static string Facing(Transform t)
        {
            Vector3 v = t.forward;
            if (v == Vector3.right) return "right";
            if (v == Vector3.up) return "up";
            if (v == Vector3.forward) return "forward";
            return Conf.V(v);
        }

        static void Basis(string name, Vector3 normal, Vector3 tangent)
        {
            Vector3.OrthoNormalize(ref normal, ref tangent);
            Conf.Line(name + " " + Conf.V(normal) + " " + Conf.V(tangent));
        }

        protected override void Step()
        {
            Transform t = transform;
            if (Conf.Case == "rotation")
            {
                Transform node = new GameObject("Node").transform;
                node.SetParent(t, false);
                t.localRotation = new Quaternion(2.3f, -4.1f, 0.15f, 1.3f);
                Conf.Line("parent " + Conf.Q(t.localRotation));
                Quaternion q = new Quaternion(-0.12f, 0.7f, 3.6f, -0.45f);
                node.localRotation = q;
                Conf.Line("local " + Conf.Q(node.localRotation) + " " + Conf.Q(node.rotation));
                node.rotation = q;
                Conf.Line("world " + Conf.Q(node.localRotation) + " " + Conf.Q(node.rotation));
                node.SetPositionAndRotation(Vector3.one, q);
                Conf.Line("pose " + Conf.Q(node.localRotation));
                node.SetLocalPositionAndRotation(Vector3.zero, q);
                Conf.Line("local pose " + Conf.Q(node.localRotation));
                Vector3 f = new Vector3(2.7f, -1.1f, 5.4f);
                Vector3 u = new Vector3(0.7f, 3.7f, -0.25f);
                Conf.Line("look w " + Conf.Q(Quaternion.LookRotation(f, u)));
                Conf.Line("look x " + Conf.Q(Quaternion.LookRotation(-f, -u)));
                Conf.Line("look y " + Conf.Q(Quaternion.LookRotation(-f, u)));
                Conf.Line("look z " + Conf.Q(Quaternion.LookRotation(f, -u)));
                Finish();
                return;
            }
            Quaternion roll = Quaternion.AngleAxis(90, Vector3.forward);
            if (Conf.Case == "orbit")
            {
                t.SetPositionAndRotation(Vector3.forward, roll);
                t.RotateAround(Vector3.zero, 2 * Vector3.up, 90);
                Conf.Line("orbit " + Facing(t) + " " + Conf.B(t.position == Vector3.right));
                t.rotation = roll;
                t.Rotate(Vector3.up, 90, Space.Self);
                Conf.Line("self " + Facing(t));
                Finish();
                return;
            }
            t.position = Vector3.right;

            // The old two-argument overloads take radians and rotate in place.
#pragma warning disable 0618
            t.rotation = roll;
            t.RotateAround(Vector3.up, Mathf.PI / 2);
            Conf.Line("world " + Facing(t) + " " + Conf.B(t.position == Vector3.right));
            t.rotation = roll;
            t.RotateAroundLocal(Vector3.up, Mathf.PI / 2);
            Conf.Line("local " + Facing(t) + " " + Conf.B(t.position == Vector3.right));
            t.rotation = roll;
            Transform child = new GameObject("Child").transform;
            child.SetParent(t, false);
            child.RotateAround(Vector3.up, Mathf.PI / 2);
            Conf.Line("parented world " + Facing(child));
            child.localRotation = Quaternion.identity;
            child.RotateAroundLocal(Vector3.up, Mathf.PI / 2);
            Conf.Line("parented local " + Facing(child));
#pragma warning restore 0618

            Basis("project", new Vector3(0, 2, 0), new Vector3(3, 4, 0));
            Basis("zero", Vector3.zero, Vector3.zero);
            Basis("parallel", Vector3.forward, Vector3.forward);
            Basis("tiny", new Vector3(0, 1e-6f, 0), new Vector3(0, 0, 1e-6f));
            Finish();
        }
    }
}
