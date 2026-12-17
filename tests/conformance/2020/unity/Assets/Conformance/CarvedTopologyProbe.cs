using System.Collections.Generic;
using UnityEngine;
using UnityEngine.AI;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("carved-topology")]
    public class CarvedTopologyProbe : Probe
    {
        public override int Frames { get { return 228; } }
        NavMeshAgent agent;

        struct TriRec
        {
            public Vector3 a, b, c;
            public float cx, cz;
        }

        static string Mm(float f)
        {
            return Conf.P(Mathf.Round(f * 1000f) / 1000f);
        }

        static string Point(Vector3 v)
        {
            return Mm(v.x) + "," + Mm(v.y) + "," + Mm(v.z);
        }

        static int CmpXZ(Vector3 a, Vector3 b)
        {
            int ax = Mathf.RoundToInt(a.x * 10000f);
            int bx = Mathf.RoundToInt(b.x * 10000f);
            if (ax != bx) return ax.CompareTo(bx);
            int az = Mathf.RoundToInt(a.z * 10000f);
            int bz = Mathf.RoundToInt(b.z * 10000f);
            return az.CompareTo(bz);
        }

        static bool InBoxRegion(Vector3 v)
        {
            return v.x >= -2.5f && v.x <= 2.5f && v.z >= -2.5f && v.z <= 2.5f;
        }

        static bool PointStrictlyOnSegmentXZ(Vector3 p, Vector3 a, Vector3 b)
        {
            float abx = b.x - a.x, abz = b.z - a.z;
            float len2 = abx * abx + abz * abz;
            if (len2 < 1e-8f) return false;
            float apx = p.x - a.x, apz = p.z - a.z;
            float t = (apx * abx + apz * abz) / len2;
            if (t <= 0.005f || t >= 0.995f) return false;
            float projx = a.x + t * abx - p.x;
            float projz = a.z + t * abz - p.z;
            return projx * projx + projz * projz < 1e-6f;
        }

        void LogTriangulation()
        {
            var tri = NavMesh.CalculateTriangulation();
            int triCount = tri.indices.Length / 3;
            float area = 0f;
            var nearTris = new List<TriRec>();
            var uniqueVerts = new Dictionary<long, Vector3>();

            for (int i = 0; i < triCount; ++i)
            {
                Vector3 v0 = tri.vertices[tri.indices[3 * i]];
                Vector3 v1 = tri.vertices[tri.indices[3 * i + 1]];
                Vector3 v2 = tri.vertices[tri.indices[3 * i + 2]];
                area += 0.5f * Vector3.Cross(v1 - v0, v2 - v0).magnitude;

                if (InBoxRegion(v0) || InBoxRegion(v1) || InBoxRegion(v2))
                {
                    // Rotate vertex cyclic order to start at lexicographically smallest (x,z).
                    Vector3 a = v0, b = v1, c = v2;
                    if (CmpXZ(b, a) < 0 && CmpXZ(b, c) <= 0) { a = v1; b = v2; c = v0; }
                    else if (CmpXZ(c, a) < 0 && CmpXZ(c, b) < 0) { a = v2; b = v0; c = v1; }
                    nearTris.Add(new TriRec
                    {
                        a = a,
                        b = b,
                        c = c,
                        cx = (a.x + b.x + c.x) / 3f,
                        cz = (a.z + b.z + c.z) / 3f
                    });
                    foreach (var v in new[] { a, b, c })
                    {
                        long key = ((long)Mathf.RoundToInt(v.x * 10000f) << 32) | (uint)Mathf.RoundToInt(v.z * 10000f);
                        if (!uniqueVerts.ContainsKey(key)) uniqueVerts[key] = v;
                    }
                }
            }

            nearTris.Sort((u, v) =>
            {
                int cmp = Mathf.RoundToInt(u.cx * 10000f).CompareTo(Mathf.RoundToInt(v.cx * 10000f));
                if (cmp != 0) return cmp;
                cmp = Mathf.RoundToInt(u.cz * 10000f).CompareTo(Mathf.RoundToInt(v.cz * 10000f));
                if (cmp != 0) return cmp;
                cmp = CmpXZ(u.a, v.a);
                if (cmp != 0) return cmp;
                cmp = CmpXZ(u.b, v.b);
                return cmp != 0 ? cmp : CmpXZ(u.c, v.c);
            });

            int tjunctions = 0;
            foreach (var p in uniqueVerts.Values)
            {
                foreach (var t in nearTris)
                {
                    if (PointStrictlyOnSegmentXZ(p, t.a, t.b) ||
                        PointStrictlyOnSegmentXZ(p, t.b, t.c) ||
                        PointStrictlyOnSegmentXZ(p, t.c, t.a))
                    {
                        tjunctions++;
                        break;
                    }
                }
            }

            Conf.Begin("tri");
            Conf.Add("tris", triCount);
            Conf.Add("area", Conf.P(Mathf.Round(area * 100f) / 100f));
            Conf.Add("tjunctions", tjunctions);
            Conf.End();
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                SceneManager.LoadScene("CarvedTopology", LoadSceneMode.Additive);
                return;
            }
            if (Frame < 5) return;
            if (Frame == 5)
            {
                LogTriangulation();
                var walker = new GameObject("Walker");
                // ~2.2m north of SW carved corner (-0.9, -1.9), along the box's west face.
                walker.transform.position = new Vector3(-1.60f, 0f, 0.25f);
                agent = walker.AddComponent<NavMeshAgent>();
                agent.speed = 5f;
                agent.radius = 0.5f;
                agent.height = 1.8f;
                agent.acceleration = 50f;
                agent.autoBraking = false;
                agent.obstacleAvoidanceType = ObstacleAvoidanceType.HighQualityObstacleAvoidance;
                if (!agent.SetDestination(new Vector3(3.5f, 0f, -2.01f)))
                    Conf.Line("ERROR destination rejected");
                return;
            }

            int tick = Frame - 6;
            Conf.Begin("frame");
            Conf.Add("tick", tick);
            Conf.Add("pending", Conf.B(agent.pathPending));
            Conf.Add("path", Conf.B(agent.hasPath));
            Conf.Add("target", Point(agent.steeringTarget));
            Conf.Add("desired", Point(agent.desiredVelocity));
            Conf.Add("velocity", Point(agent.velocity));
            Conf.Add("position", Point(agent.nextPosition));
            Conf.End();
            if (tick == 219)
            {
                if (agent.nextPosition.x <= 0f) Conf.Line("ERROR walker never rounded the SW corner");
                Finish();
            }
        }
    }
}
