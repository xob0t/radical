using UnityEngine;
using UnityEngine.AI;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("wall-onset")]
    public class WallOnsetProbe : Probe
    {
        public const int Lanes = 18;
        public static int Angle(int i) { return i / 6 * 12; }
        public static int X(int i) { return (i - 9) * 24; }
        public static int Turn(int i) { return i % 6 == 4 ? 1 : -1; }
        public override int Frames { get { return 190; } }

        NavMeshAgent[] agents = new NavMeshAgent[Lanes];
        Vector3[] direct = new Vector3[Lanes];
        int[] deflection = new int[Lanes];
        int[] first = new int[Lanes];
        int[] onset = new int[Lanes];

        void StartLane(int i)
        {
            var walker = new GameObject("Walker");
            float grade = Mathf.Tan(Angle(i) * Mathf.Deg2Rad);
            walker.transform.position = new Vector3(X(i) + Turn(i) * 0.1f, 6.5f * grade, -2.5f);
            var a = agents[i] = walker.AddComponent<NavMeshAgent>();
            a.speed = i % 6 == 3 ? 4 : 5;
            a.radius = i % 6 == 1 ? 0.25f : i % 6 == 2 ? 0.75f : 0.5f;
            a.acceleration = 50;
            a.autoBraking = false;
            a.obstacleAvoidanceType = i % 6 == 5 ? ObstacleAvoidanceType.NoObstacleAvoidance :
                                                  ObstacleAvoidanceType.HighQualityObstacleAvoidance;
            if (!a.SetDestination(new Vector3(X(i) + Turn(i) * 8, 0, 5.5f)))
                Conf.Line("ERROR destination rejected");
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                SceneManager.LoadScene("WallOnset", LoadSceneMode.Additive);
                return;
            }
            bool carved = Conf.Case == "carved";
            int start = carved ? 10 : 1;
            if (carved && Frame <= start)
            {
                // Cut the floor behind the first walker. Verify the hole before
                // comparing the bends elsewhere on the same NavMeshData.
                var point = new Vector3(X(0), 0, -4.5f);
                if (Frame == 1) GameObject.Find("CarveBox").transform.position = point + Vector3.up;
                if (Frame < start) return;
                NavMeshHit hit;
                if (NavMesh.SamplePosition(point, out hit, 0.25f, NavMesh.AllAreas))
                    Conf.Line("ERROR floor still walkable under box");
            }
            for (int i = 0; i < Lanes; i++)
            {
                if (Frame == start) { StartLane(i); continue; }
                var a = agents[i];
                if (a.pathPending || !a.hasPath) continue;
                if (first[i] == 0) first[i] = Frame;
                else if (onset[i] == 0 && a.nextPosition.z < 4)
                {
                    // Steering precedes integration. Compare with the direct heading
                    // at the preceding position, ignoring the vertical component.
                    Vector3 delta = a.desiredVelocity - direct[i];
                    delta.y = 0;
                    float change = delta.magnitude / a.speed;
                    if (deflection[i] == 0 && change > 0.001f) deflection[i] = Frame - first[i];
                    if (change > 0.05f) onset[i] = Frame - first[i];
                }
                direct[i] = (a.steeringTarget - a.nextPosition).normalized * a.speed;
            }
            if (Frame != Frames - 1) return;
            for (int i = 0; i < Lanes; i++)
            {
                if (first[i] == 0 || agents[i].nextPosition.z < 3) Conf.Line("ERROR lane stalled " + i);
                Conf.Begin("lane");
                Conf.Add("grade", Angle(i));
                Conf.Add("variant", i % 6);
                Conf.Add("deflection", deflection[i]);
                Conf.Add("onset", onset[i]);
                Conf.End();
            }
            Finish();
        }
    }
}
