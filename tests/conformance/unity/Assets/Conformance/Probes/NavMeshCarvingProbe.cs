using UnityEngine;
using UnityEngine.AI;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("navmesh-carving")]
    public class NavMeshCarvingProbe : Probe
    {
        public override int Frames { get { return 56; } }
        GameObject box;

        protected override void Step()
        {
            if (Frame == 0) SceneManager.LoadScene("NavMeshCarving", LoadSceneMode.Additive);
            if (Frame == 1) box = GameObject.Find("CarveBox");
            if (Frame == 12) box.transform.SetPositionAndRotation(new Vector3(4, 1, 6), Quaternion.identity);
            if (Frame == 26) box.SetActive(false);
            if (Frame == 31) box.SetActive(true);
            if (Frame == 47) Destroy(box);
            if (Frame == 11 || Frame == 14 || Frame == 25 || Frame == 30 || Frame == 46 || Frame == 55)
            {
                NavMeshHit hit;
                bool here = NavMesh.SamplePosition(Vector3.zero, out hit, 0.2f, NavMesh.AllAreas);
                bool there = NavMesh.SamplePosition(new Vector3(4, 0, 6), out hit, 0.2f, NavMesh.AllAreas);
                var path = new NavMeshPath();
                bool ok = NavMesh.CalculatePath(Vector3.left * 6, Vector3.right * 6, NavMesh.AllAreas, path);
                Conf.Line(Frame + " origin " + Conf.B(here) + " moved " + Conf.B(there) +
                          " complete " + Conf.B(ok && path.status == NavMeshPathStatus.PathComplete) +
                          " detour " + Conf.B(path.corners.Length > 2));
            }
            if (Frame == 25)
            {
                // Leave the carved tile through a portal split by the side of the box.
                var path = new NavMeshPath();
                bool ok = NavMesh.CalculatePath(new Vector3(5, 0, 10), new Vector3(5, 0, -3),
                                                NavMesh.AllAreas, path);
                var corners = path.corners;
                Conf.Line("split portal " + Conf.B(ok && path.status == NavMeshPathStatus.PathComplete) +
                          " follows box " + Conf.B(corners.Length == 4 && corners[1].x > 5 &&
                                                   corners[2].z > 3 && corners[2].z < 4));
            }
            if (Frame == 55) Finish();
        }
    }
}
