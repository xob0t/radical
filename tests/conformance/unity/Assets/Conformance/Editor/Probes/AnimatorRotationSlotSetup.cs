using UnityEditor;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class AnimatorRotationSlotSetup
    {
        [ProbeSetup]
        static void Setup(AnimatorRotationSlotProbe p)
        {
            var controller = NewController("RotationSlot.controller");
            var sm = controller.layers[0].stateMachine;

            var quat = new AnimationClip { name = "Quat", frameRate = 60f };
            quat.SetCurve("Joint", typeof(Transform), "m_LocalRotation.x", AnimationCurve.Constant(0f, 1f, 0f));
            quat.SetCurve("Joint", typeof(Transform), "m_LocalRotation.y", AnimationCurve.Constant(0f, 1f, 0f));
            quat.SetCurve("Joint", typeof(Transform), "m_LocalRotation.z", AnimationCurve.Constant(0f, 1f, 0f));
            quat.SetCurve("Joint", typeof(Transform), "m_LocalRotation.w", AnimationCurve.Constant(0f, 1f, 1f));

            var euler = new AnimationClip { name = "Euler", frameRate = 60f };
            euler.SetCurve("Joint", typeof(Transform), "localEulerAnglesRaw.x", AnimationCurve.Constant(0f, 1f, 0f));
            euler.SetCurve("Joint", typeof(Transform), "localEulerAnglesRaw.y", AnimationCurve.Constant(0f, 1f, 0f));
            euler.SetCurve("Joint", typeof(Transform), "localEulerAnglesRaw.z", AnimationCurve.Constant(0f, 1f, 45f));

            var rest = Clip("Rest", 1f, 0f, 0f);

            AssetDatabase.AddObjectToAsset(quat, controller);
            AssetDatabase.AddObjectToAsset(euler, controller);
            AssetDatabase.AddObjectToAsset(rest, controller);

            var stQ = sm.AddState("Quat");
            stQ.motion = quat;
            stQ.writeDefaultValues = true;

            var stE = sm.AddState("Euler");
            stE.motion = euler;
            stE.writeDefaultValues = true;

            var stR = sm.AddState("Rest");
            stR.motion = rest;
            stR.writeDefaultValues = true;

            sm.defaultState = stQ;

            Transform body;
            p.actor = Actor(p.transform, "Actor", controller, out body);
            p.joint = Child(p.actor.transform, "Joint").transform;
            p.joint.localRotation = Quaternion.Euler(0f, 0f, 90f);
        }
    }
}
