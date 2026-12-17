using System;
using System.Collections.Generic;
using UnityEngine;
using UnityEngine.AI;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("carved-capsule")]
    public class CarvedCapsuleProbe : Probe
    {
        public override int Frames { get { return Conf.Case == "ramp" ? 230 : 10; } }
        NavMeshAgent agent;

        static string Point(Vector3 v)
        {
            return Conf.P(v.x) + "," + Conf.P(v.y) + "," + Conf.P(v.z);
        }

        static long VertexKey(Vector3 v)
        {
            int qx = Mathf.RoundToInt(v.x * 10000f);
            int qz = Mathf.RoundToInt(v.z * 10000f);
            return ((long)qx << 32) | (uint)qz;
        }

        static void AddEdge(Dictionary<string, int> counts, long a, long b)
        {
            long lo = a < b ? a : b;
            long hi = a < b ? b : a;
            string k = lo + ":" + hi;
            int c;
            counts.TryGetValue(k, out c);
            counts[k] = c + 1;
        }

        static void LogHole(string name, Vector2 center, float searchRadius,
                            Dictionary<long, Vector3> boundaryVerts)
        {
            var pts = new List<Vector3>();
            foreach (var v in boundaryVerts.Values)
            {
                if (Mathf.Abs(v.x) > 8.5f || Mathf.Abs(v.z) > 8.5f) continue;
                float dx = v.x - center.x;
                float dz = v.z - center.y;
                if (dx * dx + dz * dz <= searchRadius * searchRadius)
                    pts.Add(v);
            }
            pts.Sort((a, b) =>
            {
                float aa = Mathf.Atan2(a.z - center.y, a.x - center.x);
                float ab = Mathf.Atan2(b.z - center.y, b.x - center.x);
                int cmp = aa.CompareTo(ab);
                if (cmp != 0) return cmp;
                float da = (a.x - center.x) * (a.x - center.x) + (a.z - center.y) * (a.z - center.y);
                float db = (b.x - center.x) * (b.x - center.x) + (b.z - center.y) * (b.z - center.y);
                return da.CompareTo(db);
            });
            Conf.Begin("hole");
            Conf.Add("name", name);
            Conf.Add("count", pts.Count);
            Conf.End();
            for (int i = 0; i < pts.Count; ++i)
            {
                float dx = pts[i].x - center.x;
                float dz = pts[i].z - center.y;
                float r = Mathf.Sqrt(dx * dx + dz * dz);
                Conf.Begin("hv");
                Conf.Add("name", name);
                Conf.Add("i", i);
                Conf.Add("x", Conf.P(pts[i].x));
                Conf.Add("z", Conf.P(pts[i].z));
                Conf.Add("r", Conf.P(r));
                Conf.End();
            }
        }

        static void LogSample(string tag, Vector3 p, float maxDist, bool includePos = true)
        {
            NavMeshHit hit;
            bool ok = NavMesh.SamplePosition(p, out hit, maxDist, NavMesh.AllAreas);
            Conf.Begin("sample");
            Conf.Add("tag", tag);
            Conf.Add("hit", Conf.B(ok));
            if (ok)
            {
                Conf.Add("dist", Conf.P(hit.distance));
                if (includePos) Conf.Add("pos", Point(hit.position));
            }
            Conf.End();
        }

        void RunShape()
        {
            if (Frame == 0)
            {
                SceneManager.LoadScene("CarvedCapsuleShape", LoadSceneMode.Additive);
                return;
            }
            if (Frame < 6) return;

            var tri = NavMesh.CalculateTriangulation();
            float area = 0f;
            var edgeCounts = new Dictionary<string, int>();
            var keyToVert = new Dictionary<long, Vector3>();
            int triCount = tri.indices.Length / 3;
            for (int i = 0; i < triCount; ++i)
            {
                Vector3 v0 = tri.vertices[tri.indices[3 * i]];
                Vector3 v1 = tri.vertices[tri.indices[3 * i + 1]];
                Vector3 v2 = tri.vertices[tri.indices[3 * i + 2]];
                area += 0.5f * Vector3.Cross(v1 - v0, v2 - v0).magnitude;
                long k0 = VertexKey(v0), k1 = VertexKey(v1), k2 = VertexKey(v2);
                if (!keyToVert.ContainsKey(k0)) keyToVert[k0] = v0;
                if (!keyToVert.ContainsKey(k1)) keyToVert[k1] = v1;
                if (!keyToVert.ContainsKey(k2)) keyToVert[k2] = v2;
                AddEdge(edgeCounts, k0, k1);
                AddEdge(edgeCounts, k1, k2);
                AddEdge(edgeCounts, k2, k0);
            }
            var boundaryVerts = new Dictionary<long, Vector3>();
            foreach (var kv in edgeCounts)
            {
                if (kv.Value != 1) continue;
                int sep = kv.Key.IndexOf(':');
                long a = long.Parse(kv.Key.Substring(0, sep));
                long b = long.Parse(kv.Key.Substring(sep + 1));
                boundaryVerts[a] = keyToVert[a];
                boundaryVerts[b] = keyToVert[b];
            }

            Conf.Begin("tri");
            Conf.Add("verts", tri.vertices.Length);
            Conf.Add("tris", triCount);
            Conf.Add("area", Conf.P(area));
            Conf.End();

            LogHole("A", new Vector2(0f, 0f), 2.5f, boundaryVerts);
            LogHole("B", new Vector2(6f, 0f), 2.5f, boundaryVerts);
            LogHole("CLow", new Vector2(-6f, 0f), 2.5f, boundaryVerts);
            LogHole("CHigh", new Vector2(-6f, 6f), 2.5f, boundaryVerts);

            LogSample("A_center", new Vector3(0f, 0f, 0f), 2.0f, false);
            for (int i = 0; i < 16; ++i)
            {
                float rad = (i * 22.5f + 7f) * Mathf.Deg2Rad;
                LogSample("A_" + i, new Vector3(0.5f * Mathf.Cos(rad), 0f, 0.5f * Mathf.Sin(rad)), 2.0f);
            }
            LogSample("B_center", new Vector3(6f, 0f, 0f), 2.0f, false);
            for (int i = 0; i < 16; ++i)
            {
                float rad = i * 22.5f * Mathf.Deg2Rad;
                LogSample("B_" + i, new Vector3(6f + 0.5f * Mathf.Cos(rad), 0f, 0.5f * Mathf.Sin(rad)), 2.0f);
            }
            LogSample("CLow_center", new Vector3(-6f, 0f, 0f), 2.0f, false);
            LogSample("CHigh_center", new Vector3(-6f, 0f, 6f), 2.0f);
            Finish();
        }

        void RunRamp()
        {
            if (Frame == 0)
            {
                SceneManager.LoadScene("CarvedCapsuleRamp", LoadSceneMode.Additive);
                return;
            }
            if (Frame < 3) return;
            if (Frame == 3)
            {
                var walker = new GameObject("Walker");
                float height = 7.5f * Mathf.Tan(16f * Mathf.Deg2Rad);
                walker.transform.position = new Vector3(-0.15f, height, -7.5f);
                agent = walker.AddComponent<NavMeshAgent>();
                agent.speed = 5f;
                agent.radius = 0.5f;
                agent.height = 2.0f;
                agent.acceleration = 50f;
                agent.autoBraking = false;
                agent.obstacleAvoidanceType = ObstacleAvoidanceType.HighQualityObstacleAvoidance;
                if (!agent.SetDestination(new Vector3(-8f, 0f, 1.5f)))
                    Conf.Line("ERROR destination rejected");
                return;
            }

            int tick = Frame - 4;
            Conf.Begin("frame");
            Conf.Add("tick", tick);
            Conf.Add("pending", Conf.B(agent.pathPending));
            Conf.Add("path", Conf.B(agent.hasPath));
            Conf.Add("target", Point(agent.steeringTarget));
            Conf.Add("desired", Point(agent.desiredVelocity));
            Conf.Add("velocity", Point(agent.velocity));
            Conf.Add("position", Point(agent.nextPosition));
            Conf.End();
            if (tick == 225)
            {
                if (agent.nextPosition.z <= 0f) Conf.Line("ERROR walker never crossed the bend");
                Finish();
            }
        }

        protected override void Step()
        {
            if (Conf.Case == "ramp") RunRamp();
            else RunShape();
        }
    }
}
