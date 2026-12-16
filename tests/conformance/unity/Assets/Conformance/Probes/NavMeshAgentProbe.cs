using UnityEngine;
using UnityEngine.AI;

namespace RadicalConformance
{
    [ConformanceProbe("navmesh-agent")]
    public class NavMeshAgentProbe : Probe
    {
        public NavMeshAgent agent;

        static void Record(string label, NavMeshAgent a)
        {
            Conf.Line(label + " enabled=" + Conf.B(a.enabled) + " mesh=" + Conf.B(a.isOnNavMesh) +
                      " pending=" + Conf.B(a.pathPending) + " type=" + a.agentTypeID + " mask=" + a.areaMask +
                      " priority=" + a.avoidancePriority + " avoidance=" + (int)a.obstacleAvoidanceType);
            Conf.Line("size=" + Conf.V(new Vector3(a.radius, a.height, a.baseOffset)) +
                      " motion=" + Conf.V(new Vector3(a.speed, a.acceleration, a.angularSpeed)) +
                      " stop=" + Conf.F(a.stoppingDistance));
            Conf.Line("auto=" + Conf.B(a.autoRepath) + Conf.B(a.autoBraking) + Conf.B(a.autoTraverseOffMeshLink) +
                      " update=" + Conf.B(a.updatePosition) + Conf.B(a.updateRotation) + Conf.B(a.updateUpAxis));
        }

        protected override void Step()
        {
            if (Frame != 0) return;
            Record("scene", agent);
            agent.speed = 6.25f;
            agent.updateRotation = agent.updatePosition = agent.updateUpAxis = false;
            Record("changed", agent);
            Record("clone", Instantiate(agent));
            var go = new GameObject("Inactive");
            go.SetActive(false);
            Record("added", go.AddComponent<NavMeshAgent>());
            Finish();
        }
    }
}
