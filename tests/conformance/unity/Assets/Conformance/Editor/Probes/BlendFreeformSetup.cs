using UnityEditor.Animations;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class BlendFreeformSetup
    {
        [ProbeSetup]
        static void Setup(BlendFreeformProbe probe)
        {
            var c = NewController("BlendFreeform.controller");
            c.AddParameter("X", AnimatorControllerParameterType.Float);
            c.AddParameter("Y", AnimatorControllerParameterType.Float);
            var points = new [] {
                Vector2.zero, Vector2.right, new Vector2(2, 0), Vector2.up,
                Vector2.left, new Vector2(0, -2), new Vector2(0.8f, 0.9f)
            };
            probe.actor = Actor(probe.transform, "Mover", c, out var body);
            var children = new ChildMotion[points.Length];
            for (int i = 0; i < points.Length; i++)
            {
                Child(body, "Marker" + i);
                var clip = new AnimationClip { name = "Weight" + i };
                // A basis pose per motion makes the sampled X coordinates the entire weight vector.
                for (int j = 0; j < points.Length; j++)
                    clip.SetCurve("Body/Marker" + j, typeof(Transform), "m_LocalPosition.x",
                                  AnimationCurve.Constant(0f, 1f, i == j ? 1f : 0f));
                Save(clip, "Freeform" + i + ".anim");
                children[i] = new ChildMotion { motion = clip, position = points[i], timeScale = 1f };
            }
            foreach (var type in new [] { BlendTreeType.FreeformDirectional2D, BlendTreeType.FreeformCartesian2D })
            {
                var name = type.ToString();
                var tree = new BlendTree { name = name, blendType = type, blendParameter = "X",
                                           blendParameterY = "Y", children = children };
                Save(tree, name + ".asset");
                c.layers[0].stateMachine.AddState(name).motion = tree;
            }
        }
    }
}
