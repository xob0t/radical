// The visibility probe (VisibilityProbe.cs): the "animation" case's object, serialized (an Animator added at run time
// isn't what a game has): inactive until the case turns it on, its sprite set by the probe.
using UnityEditor;
using UnityEditor.Animations;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class VisibilitySetup
    {
        // The SpriteRenderer's m_Enabled on from 0 to 0.1 s, off to 0.2 s, then on again (constant keys), on the
        // GameObject the Animator is on.
        static AnimatorController BlinkController()
        {
            var clip = new AnimationClip { name = "Blink" };
            var curve = Constant(new AnimationCurve(new Keyframe(0f, 1f), new Keyframe(0.1f, 0f), new Keyframe(0.2f, 1f),
                                                    new Keyframe(0.5f, 1f)));
            clip.SetCurve("", typeof(SpriteRenderer), "m_Enabled", curve);
            Save(clip, "Blink.anim");
            AnimatorController c = NewController("Blink.controller");
            c.layers[0].stateMachine.AddState("Blink").motion = clip;
            return c;
        }

        [ProbeSetup]
        static void Setup(VisibilityProbe probe)
        {
            GameObject blink = Child(probe.transform, "Anim");
            blink.SetActive(false);
            blink.AddComponent<SpriteRenderer>();
            blink.AddComponent<Animator>().runtimeAnimatorController = BlinkController();
            blink.AddComponent<VisibilityWatcher>();
        }
    }
}
