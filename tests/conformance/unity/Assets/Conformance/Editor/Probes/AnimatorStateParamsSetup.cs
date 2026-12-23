// The animator-state-params probe (AnimatorStateParamsProbe.cs): an Actor whose states bind speedParameter,
// timeParameter and cycleOffsetParameter to valid Float and deleted (dangling) parameters.
using UnityEditor;
using UnityEditor.Animations;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class AnimatorStateParamsSetup
    {
        static AnimatorController Controller()
        {
            AnimationClip ramp = Clip("StateParamRamp", 1f, 0f, 1f);
            AnimationClipSettings settings = AnimationUtility.GetAnimationClipSettings(ramp);
            settings.loopTime = true;
            AnimationUtility.SetAnimationClipSettings(ramp, settings);
            Save(ramp, "StateParamRamp.anim");

            AnimatorController c = NewController("StateParams.controller");
            c.AddParameter(new AnimatorControllerParameter
            {
                name = "FloatSpeed", type = AnimatorControllerParameterType.Float, defaultFloat = 2f
            });
            c.AddParameter(new AnimatorControllerParameter
            {
                name = "FloatCycle", type = AnimatorControllerParameterType.Float, defaultFloat = 0.6f
            });
            // Add then remove these parameters after binding states so the serialized StateConstant retains
            // dangling parameter hashes (the same way an AnimatorController asset holds deleted parameters).
            c.AddParameter("MissingSpeed", AnimatorControllerParameterType.Float);
            c.AddParameter("MissingTime", AnimatorControllerParameterType.Float);
            c.AddParameter("MissingCycle", AnimatorControllerParameterType.Float);

            AnimatorStateMachine sm = c.layers[0].stateMachine;
            AnimatorState Make(string name)
            {
                AnimatorState st = sm.AddState(name);
                st.motion = ramp;
                st.speed = 1f;
                return st;
            }

            AnimatorState speedValid = Make("SpeedValid");
            speedValid.speedParameterActive = true;
            speedValid.speedParameter = "FloatSpeed";

            AnimatorState speedMissing = Make("SpeedMissing");
            speedMissing.speedParameterActive = true;
            speedMissing.speedParameter = "MissingSpeed";

            AnimatorState timeMissing = Make("TimeMissing");
            timeMissing.timeParameterActive = true;
            timeMissing.timeParameter = "MissingTime";

            AnimatorState cycleValid = Make("CycleValid");
            cycleValid.cycleOffset = 0.25f;
            cycleValid.cycleOffsetParameterActive = true;
            cycleValid.cycleOffsetParameter = "FloatCycle";

            AnimatorState cycleMissing = Make("CycleMissing");
            cycleMissing.cycleOffset = 0.25f;
            cycleMissing.cycleOffsetParameterActive = true;
            cycleMissing.cycleOffsetParameter = "MissingCycle";

            sm.defaultState = speedValid;

            // Delete the three Missing* parameters so the controller's m_Values no longer contains them.
            for (int i = c.parameters.Length - 1; i >= 0; i--)
                if (c.parameters[i].name.StartsWith("Missing"))
                    c.RemoveParameter(i);

            return c;
        }

        [ProbeSetup]
        static void Setup(AnimatorStateParamsProbe p)
        {
            Transform body;
            p.actor = Actor(p.transform, "Actor", Controller(), out body);
            p.body = body;
        }
    }
}
