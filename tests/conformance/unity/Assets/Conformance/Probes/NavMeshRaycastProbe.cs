// NavMesh.Raycast: clear ray, area-boundary hit, outer-edge hit, source==target,
// off-navmesh source, and zero area mask.
using UnityEngine;
using UnityEngine.AI;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("navmesh-raycast")]
    public class NavMeshRaycastProbe : Probe
    {
        public override int Frames { get { return 3; } }

        static void Cast(string label, Vector3 from, Vector3 to, int mask)
        {
            NavMeshHit hit;
            bool blocked = NavMesh.Raycast(from, to, out hit, mask);
            Conf.Begin("nmray");
            Conf.Add("label", label);
            Conf.Add("ret", Conf.B(blocked));
            Conf.Add("hit", Conf.B(hit.hit));
            Conf.Add("mask", hit.mask);
            Conf.Add("dist", float.IsInfinity(hit.distance) ? "inf" : Conf.P(hit.distance));
            Conf.Add("pos", float.IsInfinity(hit.position.x) ? "inf"
                : Conf.P(hit.position.x) + "," + Conf.P(hit.position.y) + "," + Conf.P(hit.position.z));
            Conf.Add("n", Conf.P(hit.normal.x) + "," + Conf.P(hit.normal.y) + "," + Conf.P(hit.normal.z));
            Conf.End();
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                SceneManager.LoadScene("NavMeshTriangulation", LoadSceneMode.Additive);
                return;
            }
            Cast("clear-area0", new Vector3(2, 2, 0), new Vector3(5, 2, 0), NavMesh.AllAreas);
            Cast("clear-cross", new Vector3(2, 2, 0), new Vector3(10, 2, 0), NavMesh.AllAreas);
            Cast("blocked-area", new Vector3(2, 2, 0), new Vector3(10, 2, 0), 1 << 0);
            Cast("blocked-north", new Vector3(2, 2, 0), new Vector3(2, 2, 10), NavMesh.AllAreas);
            Cast("blocked-west", new Vector3(2, 2, 0), new Vector3(-5, 2, 0), NavMesh.AllAreas);
            Cast("same-point", new Vector3(2, 2, 0), new Vector3(2, 2, 0), NavMesh.AllAreas);
            Cast("off-mesh", new Vector3(100, 2, 100), new Vector3(105, 2, 100), NavMesh.AllAreas);
            Cast("zero-mask", new Vector3(2, 2, 0), new Vector3(5, 2, 0), 0);
            Finish();
        }
    }
}
