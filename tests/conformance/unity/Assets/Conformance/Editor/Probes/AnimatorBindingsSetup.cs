using UnityEditor.Animations;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class AnimatorBindingsSetup
    {
        [ProbeSetup]
        static void Setup(AnimatorBindingsProbe probe)
        {
            AnimatorController c = NewController("Bindings.controller");
            c.AddParameter("Speed", AnimatorControllerParameterType.Float);
            c.AddParameter("Mode", AnimatorControllerParameterType.Int);
            c.AddParameter("Ready", AnimatorControllerParameterType.Bool);
            AnimatorState idle = c.layers[0].stateMachine.AddState("Idle");
            idle.AddStateMachineBehaviour<AnimatorMarker>().value = 17;
            probe.first = Actor(probe.transform, "First", c, out _);
            probe.second = Actor(probe.transform, "Second", c, out _);
        }
    }
}
