using UnityEngine;
using UnityEngine.AI;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("navmesh-boundary-refresh")]
    public class NavMeshBoundaryRefreshProbe : Probe
    {
        public override int Frames { get { return 421; } }
        NavMeshAgent agent;
        int crossed, slowed;

        void Begin(float radius)
        {
            var walker = new GameObject("Walker");
            walker.transform.position = new Vector3(3, 0, 1);
            agent = walker.AddComponent<NavMeshAgent>();
            agent.radius = radius;
            agent.speed = 5;
            agent.acceleration = 50;
            agent.autoBraking = false;
            agent.obstacleAvoidanceType = ObstacleAvoidanceType.HighQualityObstacleAvoidance;
            agent.SetDestination(new Vector3(13, 0, 7));
            crossed = slowed = -1;
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                SceneManager.LoadScene("NavMeshBoundaryRefresh", LoadSceneMode.Additive);
                return;
            }
            int tick = (Frame - 1) % 140;
            if (tick == 0) Begin(Frame == 1 ? 0.25f : Frame == 141 ? 0.5f : 0.75f);
            else if (agent.hasPath && !agent.pathPending)
            {
                if (crossed < 0 && agent.nextPosition.x >= 8) crossed = tick;
                if (slowed < 0 && agent.desiredVelocity.magnitude < 4.75f) slowed = tick;
            }
            if (tick == 139)
            {
                Conf.Begin("turn");
                Conf.Add("radius", Conf.F(agent.radius));
                Conf.Add("ticks", crossed >= 0 && slowed >= 0 ? slowed - crossed : -1);
                Conf.End();
                Destroy(agent.gameObject);
                if (Frame == Frames - 1) Finish();
            }
        }
    }
}
