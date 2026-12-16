using UnityEngine;
using UnityEngine.AI;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("navmesh-triangulation")]
    public class NavMeshTriangulationProbe : Probe
    {
        public override int Frames { get { return 2; } }

        static void Dump(NavMeshTriangulation mesh)
        {
            Conf.Line("vertices " + mesh.vertices.Length + " indices " + mesh.indices.Length + " areas " + mesh.areas.Length);
            for (int i = 0; i < mesh.vertices.Length; ++i)
            {
                var v = mesh.vertices[i];
                Conf.Line("v " + Conf.P(v.x) + " " + Conf.P(v.y) + " " + Conf.P(v.z));
            }
            for (int i = 0; i < mesh.areas.Length; ++i)
                Conf.Line("tri " + mesh.indices[3*i] + " " + mesh.indices[3*i+1] + " " + mesh.indices[3*i+2] +
                          " area " + mesh.areas[i]);
        }

        protected override void Step()
        {
            Dump(NavMesh.CalculateTriangulation());
            if (Frame == 0) SceneManager.LoadScene("NavMeshTriangulation", LoadSceneMode.Additive);
            else Finish();
        }
    }
}
