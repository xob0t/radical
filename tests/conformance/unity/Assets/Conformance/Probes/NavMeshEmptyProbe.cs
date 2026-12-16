using UnityEngine;
using UnityEngine.AI;

namespace RadicalConformance
{
    [ConformanceProbe("navmesh-empty")]
    public class NavMeshEmptyProbe : Probe
    {
        static void Inspect(NavMeshPath path)
        {
            var buffer = new[] { Vector3.one };
            Conf.Line("path " + (int)path.status + " " + path.corners.Length + " " +
                      path.GetCornersNonAlloc(buffer) + " " + Conf.F(buffer[0].x));
        }

        protected override void Step()
        {
            NavMeshHit hit;
            bool found = NavMesh.SamplePosition(Vector3.one, out hit, 2, NavMesh.AllAreas);
            Conf.Line("sample " + Conf.B(found) + " " + Conf.B(hit.hit) + " " + hit.mask + " " +
                      Conf.F(hit.distance) + " " + Conf.F(hit.position.x) + " " + Conf.F(hit.normal.y));
            var path = new NavMeshPath();
            Inspect(path);
            Conf.Line("calculate " + Conf.B(NavMesh.CalculatePath(Vector3.one, Vector3.zero, NavMesh.AllAreas, path)));
            Inspect(path);
            path.ClearCorners();
            Inspect(path);
            Finish();
        }
    }
}
