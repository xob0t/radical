using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("transform-negative-scale")]
    public class TransformNegativeScaleProbe : Probe
    {
        static string Q3(Quaternion q)
        {
            if (q.w < 0f) q = new Quaternion(-q.x, -q.y, -q.z, -q.w);
            return $"{q.x:F4},{q.y:F4},{q.z:F4},{q.w:F4}";
        }

        static string V3(Vector3 v) => $"{v.x:F4},{v.y:F4},{v.z:F4}";

        static void Check(string tag, Vector3 pScale, Quaternion pRot, Vector3 cScale, Quaternion targetRot)
        {
            var p = new GameObject("P_" + tag).transform;
            var c = new GameObject("C_" + tag).transform;
            p.localScale = pScale;
            p.localRotation = pRot;
            c.SetParent(p, false);
            c.localScale = cScale;

            c.rotation = targetRot;
            Conf.Line($"{tag} set lr={Q3(c.localRotation)} wr={Q3(c.rotation)} ls={V3(c.lossyScale)} " +
                      $"td={V3(c.TransformDirection(Vector3.right))} tv={V3(c.TransformVector(Vector3.right))} " +
                      $"wd={V3(c.TransformVector(Vector3.down))}");

            c.localRotation = targetRot;
            Conf.Line($"{tag} get lr={Q3(c.localRotation)} wr={Q3(c.rotation)} " +
                      $"td={V3(c.TransformDirection(Vector3.right))} tv={V3(c.TransformVector(Vector3.right))}");

            DestroyImmediate(p.gameObject);
        }

        protected override void Step()
        {
            Quaternion qRight = Quaternion.FromToRotation(Vector3.right, new Vector3(-0.9620f, -0.2730f, 0f));
            Quaternion qDown = Quaternion.FromToRotation(Vector3.down, new Vector3(-0.9620f, -0.2730f, 0f));
            Quaternion q3d = Quaternion.Euler(23f, -41f, 37f);
            Quaternion p25 = Quaternion.Euler(0f, 0f, 25f);
            Quaternion p3d = Quaternion.Euler(15f, -20f, 25f);

            Check("pos", new Vector3(1, 1, 1), Quaternion.identity, Vector3.one, qDown);
            Check("negx", new Vector3(-1, 1, 1), Quaternion.identity, Vector3.one, qDown);
            Check("negx_cnegx", new Vector3(-1, 1, 1), Quaternion.identity, new Vector3(-1, 1, 1), qRight);
            Check("negy", new Vector3(1, -1, 1), Quaternion.identity, Vector3.one, qDown);
            Check("negxy", new Vector3(-1, -1, 1), Quaternion.identity, Vector3.one, qDown);
            Check("negxz", new Vector3(-1, 1, -1), Quaternion.identity, Vector3.one, q3d);
            Check("negxyz", new Vector3(-1, -1, -1), Quaternion.identity, Vector3.one, q3d);
            Check("nonunif", new Vector3(-2, 1, 1), Quaternion.identity, Vector3.one, qRight);
            Check("rot_negx", new Vector3(-1, 1, 1), p25, Vector3.one, qDown);
            Check("rot3d_negx", new Vector3(-1, 1, 1), p3d, Vector3.one, q3d);
            Check("zero_x", new Vector3(0, 1, 1), Quaternion.identity, Vector3.one, q3d);
            Check("zero_x_negy", new Vector3(0, -1, 1), Quaternion.identity, Vector3.one, q3d);

            // 2-level hierarchy: GP(-1,1,1) -> P(1,1,1) -> C(1,1,1) and GP(-1,1,1) -> P(-1,1,1) -> C
            var gp = new GameObject("GP").transform;
            var mid = new GameObject("Mid").transform;
            var leaf = new GameObject("Leaf").transform;
            gp.localScale = new Vector3(-1, 1, 1);
            mid.SetParent(gp, false);
            leaf.SetParent(mid, false);
            leaf.rotation = qDown;
            Conf.Line($"hier1 lr={Q3(leaf.localRotation)} wr={Q3(leaf.rotation)} wd={V3(leaf.TransformVector(Vector3.down))}");
            mid.localScale = new Vector3(-1, 1, 1);
            leaf.rotation = qDown;
            Conf.Line($"hier2 lr={Q3(leaf.localRotation)} wr={Q3(leaf.rotation)} wd={V3(leaf.TransformVector(Vector3.down))}");

            // SetParent(worldPositionStays: true) into negative-scale parent
            var free = new GameObject("Free").transform;
            free.position = new Vector3(2f, 3f, 0f);
            free.rotation = qDown;
            free.localScale = Vector3.one;
            free.SetParent(gp, true);
            Conf.Line($"reparent pos={V3(free.position)} wr={Q3(free.rotation)} lr={Q3(free.localRotation)} ls={V3(free.lossyScale)} wd={V3(free.TransformVector(Vector3.down))}");

            // BoxCollider2D bounds under GP(-1,1,1)
            var colGo = new GameObject("Col");
            colGo.transform.SetParent(gp, false);
            colGo.transform.rotation = qDown;
            var box = colGo.AddComponent<BoxCollider2D>();
            box.size = new Vector2(1f, 10f);
            Physics2D.SyncTransforms();
            Conf.Line($"box2d min={V3(box.bounds.min)} max={V3(box.bounds.max)}");

            DestroyImmediate(gp.gameObject);
            Finish();
        }
    }
}
