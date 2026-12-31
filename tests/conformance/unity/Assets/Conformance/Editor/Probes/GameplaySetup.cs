using UnityEditor;
using UnityEditor.Animations;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class GameplaySetup
    {
        static AnimatorController Controller(Probe probe, string file)
        {
            var controller = NewController(file);
            Child(probe.transform, "Body");
            Animator actor = probe.gameObject.AddComponent<Animator>();
            actor.runtimeAnimatorController = controller;
            actor.cullingMode = AnimatorCullingMode.AlwaysAnimate;
            actor.applyRootMotion = false;
            return controller;
        }

        static void Transition(AnimatorState from, AnimatorState to, AnimatorConditionMode mode)
        {
            var t = from.AddTransition(to);
            t.hasExitTime = false;
            t.duration = 0f;
            t.AddCondition(mode, 0f, "Grounded");
        }

        [ProbeSetup]
        static void Platformer(PlatformerProbe probe)
        {
            var controller = Controller(probe, "Platformer.controller");
            controller.AddParameter("Grounded", AnimatorControllerParameterType.Bool);
            var sm = controller.layers[0].stateMachine;
            var air = sm.AddState("Air");
            var ground = sm.AddState("Ground");
            var floating = Clip("Air", 1f, 1f, 1f);
            var standing = Clip("Ground", 1f, 0f, 0f);
            Save(floating, "PlatformerAir.anim");
            Save(standing, "PlatformerGround.anim");
            air.motion = floating;
            ground.motion = standing;
            sm.defaultState = air;
            Transition(air, ground, AnimatorConditionMode.If);
            Transition(ground, air, AnimatorConditionMode.IfNot);
        }

        [ProbeSetup]
        static void Combat(CombatProbe probe)
        {
            var controller = Controller(probe, "Combat.controller");
            var sm = controller.layers[0].stateMachine;
            var swing = Clip("Combo", 0.6f, 0f, 1f);
            // The first two windows close early. The third expires on the hitbox's own timer.
            AnimationUtility.SetAnimationEvents(swing, new[]
            {
                Strike(0.05f, 1), Strike(0.11f, 0), Strike(0.17f, 2), Strike(0.23f, 0), Strike(0.35f, 3)
            });
            Save(swing, "CombatCombo.anim");
            sm.defaultState = sm.AddState("Combo");
            sm.defaultState.motion = swing;
        }

        static AnimationEvent Strike(float time, int window)
        {
            return new AnimationEvent { time = time, functionName = "Strike", intParameter = window };
        }
    }
}
