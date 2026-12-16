using UnityEngine;
using UnityEngine.AI;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("navmesh-boundary")]
    public class NavMeshBoundaryProbe : Probe
    {
        public override int Frames { get { return 187; } }
        NavMeshAgent agent;
        bool bend, slowed, resumed;
        float minimum;

        void Begin(bool avoid, bool clear)
        {
            var walker = new GameObject("Walker");
            walker.transform.position = new Vector3(-3, 0, clear ? 8 : 0.2f);
            agent = walker.AddComponent<NavMeshAgent>();
            agent.speed = 5;
            agent.acceleration = 50;
            agent.autoBraking = false;
            agent.obstacleAvoidanceType = avoid ? ObstacleAvoidanceType.HighQualityObstacleAvoidance :
                                                   ObstacleAvoidanceType.NoObstacleAvoidance;
            agent.SetDestination(new Vector3(clear ? 8 : 1.35f, 0, clear ? 8 : 0.3f));
            bend = slowed = resumed = false;
            minimum = 5;
        }

        void Observe()
        {
            if (!agent.hasPath || agent.pathPending) return;
            float speed = agent.desiredVelocity.magnitude;
            if ((agent.steeringTarget - agent.destination).sqrMagnitude > 0.01f)
            {
                bend = true;
                if (speed < 3.5f) slowed = true;
            }
            else if (slowed && speed > 4.9f) resumed = true;
            minimum = Mathf.Min(minimum, speed);
        }

        void End(string name)
        {
            Conf.Line(name + " bend " + Conf.B(bend) + " slowed " + Conf.B(slowed) +
                      " resumed " + Conf.B(resumed) + " full " + Conf.B(minimum > 4.99f) +
                      " advanced " + Conf.B(agent.nextPosition.x > 0));
            Destroy(agent.gameObject);
        }

        Vector3 firstTarget;

        // Plan at rest, then travel eight equal steps toward the first corner.
        // Derive speed from the baked path so the gap does not depend on the bake.
        void Approach(int tick, float gap, bool straight)
        {
            if (tick == 0)
            {
                Begin(false, straight);
                agent.speed = 0;
                agent.acceleration = 3000;
            }
            if (tick == 1)
            {
                firstTarget = agent.steeringTarget;
                float distance = Vector3.Distance(firstTarget, agent.nextPosition);
                agent.speed = (distance - gap) / (8 * Time.deltaTime);
            }
            if (tick == 10)
            {
                float left = Vector3.Distance(firstTarget, agent.nextPosition);
                bool changed = Vector3.Distance(firstTarget, agent.steeringTarget) > 0.05f;
                Conf.Line((straight ? "goal" : "corner") + " gap " + Conf.P(left) +
                          " changed " + Conf.B(changed) + " path " + Conf.B(agent.hasPath));
                Destroy(agent.gameObject);
            }
        }

        protected override void Step()
        {
            if (Frame == 0) SceneManager.LoadScene("NavMeshBoundary", LoadSceneMode.Additive);
            else if (Frame == 1) Begin(true, false);
            else if (Frame == 85) End("wall");
            else if (Frame == 86) Begin(false, false);
            else if (Frame == 121) End("disabled");
            else if (Frame == 122) Begin(true, true);
            else if (Frame == 153) End("clear");
            else if (Frame < 153) Observe();
            else if (Frame < 165) Approach(Frame - 154, 0.012f, false);
            else if (Frame < 176) Approach(Frame - 165, 0.008f, false);
            else
            {
                Approach(Frame - 176, 0.008f, true);
                if (Frame == 186) Finish();
            }
        }
    }
}
