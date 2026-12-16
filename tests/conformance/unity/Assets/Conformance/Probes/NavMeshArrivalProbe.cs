using UnityEngine;
using UnityEngine.AI;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("navmesh-arrival")]
    public class NavMeshArrivalProbe : Probe
    {
        public override int Frames { get { return 64; } }
        NavMeshAgent cruising, shortPath, insideStop, coast;

        static NavMeshAgent Walker(float z, float distance, float stopping, bool brake)
        {
            var walker = new GameObject("Walker");
            walker.transform.position = new Vector3(0, 0, z);
            var a = walker.AddComponent<NavMeshAgent>();
            a.obstacleAvoidanceType = ObstacleAvoidanceType.NoObstacleAvoidance;
            a.speed = 4;
            a.acceleration = 20;
            a.autoBraking = brake;
            a.stoppingDistance = stopping;
            a.SetDestination(new Vector3(distance, 0, z));
            return a;
        }

        void Record(string name, NavMeshAgent a)
        {
            Conf.Line(Frame + " " + name + " x " + Conf.P(a.nextPosition.x) + " v " + Conf.P(a.velocity.x) +
                      " desired " + Conf.P(a.desiredVelocity.x) + " path " + Conf.B(a.hasPath));
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                SceneManager.LoadScene("NavMeshSteering", LoadSceneMode.Additive);
                return;
            }
            if (Frame == 1)
            {
                cruising = Walker(-6, 3.5f, 0.3f, true);
                shortPath = Walker(-2, 0.7f, 0, true);
                shortPath.isStopped = true;
                insideStop = Walker(2, 0.7f, 0.75f, true);
                coast = Walker(6, 3.5f, 0.3f, false);
                return;
            }
            if (Frame == 2 || Frame == 38 || Frame == 39 || Frame == 45 || Frame == 51 || Frame == 55 || Frame == 62)
                Record("cruise", cruising);
            if (Frame == 2 || Frame == 8 || Frame == 13 || Frame == 14 || Frame == 20 || Frame == 28 || Frame == 36)
                Record("short", shortPath);
            if (Frame == 2 || Frame == 28) Record("inside", insideStop);
            if (Frame == 39 || Frame == 47 || Frame == 48 || Frame == 53 || Frame == 62) Record("coast", coast);
            if (Frame == 7) shortPath.isStopped = false;
            if (Frame >= 8 && Frame <= 26) shortPath.SetDestination(new Vector3(0.7f, 0, -2));
            if (Frame == 62) Finish();
        }
    }
}
