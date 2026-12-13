using UnityEditor;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class AnimatorKeepDefaultsSetup
    {
        [ProbeSetup]
        static void Setup(AnimatorKeepDefaultsProbe p)
        {
            var controller = NewController("KeepDefaults.controller");
            var sm = controller.layers[0].stateMachine;
            var hide = Clip("Hide", 1f, 1f, 1f);
            hide.SetCurve("Target", typeof(GameObject), "m_IsActive", AnimationCurve.Constant(0f, 1f, 0f));
            hide.SetCurve("Target", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Constant(0f, 1f, 7f));
            hide.SetCurve("Target", typeof(SpriteRenderer), "m_Enabled", AnimationCurve.Constant(0f, 1f, 0f));
            hide.SetCurve("Target", typeof(SpriteRenderer), "m_Color.a", AnimationCurve.Constant(0f, 1f, 0.5f));
            var rest = Clip("Rest", 1f, 0f, 0f);
            AssetDatabase.AddObjectToAsset(hide, controller);
            AssetDatabase.AddObjectToAsset(rest, controller);
            sm.AddState("Hide").motion = hide;
            var idle = sm.AddState("Rest");
            idle.motion = rest;
            idle.writeDefaultValues = true;
            sm.defaultState = idle;
            var hold = sm.AddState("Hold");
            hold.motion = rest;
            hold.writeDefaultValues = false;
            Transform body;
            p.actor = Actor(p.transform, "Actor", controller, out body);
            p.target = Child(p.actor.transform, "Target");
            p.art = p.target.AddComponent<SpriteRenderer>();
            p.target.transform.localPosition = new Vector3(2f, 0f, 0f);
        }
    }
}
