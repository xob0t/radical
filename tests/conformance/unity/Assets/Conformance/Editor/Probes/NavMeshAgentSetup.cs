using UnityEngine.AI;

namespace RadicalConformance
{
    static class NavMeshAgentSetup
    {
        [ProbeSetup]
        static void Setup(NavMeshAgentProbe p)
        {
            var a = ConformanceBuild.Child(p.transform, "Agent").AddComponent<NavMeshAgent>();
            a.enabled = false;
            a.radius = 0.75f;
            a.height = 2.5f;
            a.speed = 0f;
            a.acceleration = 16f;
            a.angularSpeed = 180f;
            a.stoppingDistance = 0.25f;
            a.baseOffset = 0.5f;
            a.areaMask = 5;
            a.avoidancePriority = 23;
            a.obstacleAvoidanceType = ObstacleAvoidanceType.LowQualityObstacleAvoidance;
            a.autoRepath = a.autoBraking = a.autoTraverseOffMeshLink = false;
            p.agent = a;
        }
    }
}
