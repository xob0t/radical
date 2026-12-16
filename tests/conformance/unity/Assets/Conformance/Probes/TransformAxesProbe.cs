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
