using UnityEngine;
using UnityEngine.AI;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("navmesh-pause")]
    public class NavMeshPauseProbe : Probe
    {
        public override int Frames { get { return 6; } }
        NavMeshAgent placed, moved, warped;

        void Record(string label, NavMeshAgent agent)
        {
            Vector3 before = agent.transform.position;
            bool onMesh = agent.isOnNavMesh;
            Vector3 next = agent.nextPosition;
            Conf.Line(Frame + " " + label + " on=" + Conf.B(onMesh) +
                      " transform=" + Conf.P(before.x) + "," + Conf.P(before.y) +
                      " next=" + Conf.P(next.x) + "," + Conf.P(next.y) +
                      " after=" + Conf.P(agent.transform.position.y));
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                Time.timeScale = 0;
                SceneManager.LoadScene("NavMeshPause", LoadSceneMode.Additive);
                return;
            }
            if (Frame == 1)
            {
                placed = GameObject.Find("PlacedAgent").GetComponent<NavMeshAgent>();
                var go = new GameObject("Added");
                go.transform.position = new Vector3(0, 0.5f, 0);
                moved = go.AddComponent<NavMeshAgent>();
                Record("added", moved);
                moved.transform.position = new Vector3(0.25f, 0.625f, 0);
                warped = new GameObject("Warped").AddComponent<NavMeshAgent>();
                Conf.Line("warp=" + Conf.B(warped.Warp(new Vector3(3, 0.75f, 0))));
            }
            Conf.Line(Frame + " advancing=" + Conf.B(Time.deltaTime > 0));
            Record("placed", placed);
            Record("moved", moved);
            Record("warped", warped);
            if (Frame == 3) Time.timeScale = 1;
            if (Frame == 4) Finish();
        }
    }
}
