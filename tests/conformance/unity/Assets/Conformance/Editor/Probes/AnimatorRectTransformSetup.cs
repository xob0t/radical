using UnityEditor;
using UnityEditor.Animations;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class AnimatorRectTransformSetup
    {
        static RectTransform MakeChild(Transform parent, string name)
        {
            var go = new GameObject(name, typeof(RectTransform));
            var rt = (RectTransform)go.transform;
            rt.SetParent(parent, false);
            rt.anchorMin = new Vector2(1f, 0.5f);
            rt.anchorMax = new Vector2(1f, 0.5f);
            rt.pivot = new Vector2(0.5f, 0.5f);
            rt.sizeDelta = new Vector2(40f, 40f);
            rt.anchoredPosition = new Vector2(10f, 20f);
            rt.localPosition = new Vector3(110f, 20f, 5f);
            return rt;
        }

        [ProbeSetup]
        static void Setup(AnimatorRectTransformProbe p)
        {
            var rootGo = new GameObject("Actor", typeof(RectTransform));
            var rootRt = (RectTransform)rootGo.transform;
            rootRt.SetParent(p.transform, false);
            rootRt.sizeDelta = new Vector2(200f, 100f);
            rootRt.pivot = new Vector2(0.5f, 0.5f);

            p.rtLocalXYOnly = MakeChild(rootRt, "RtLocalXYOnly");
            p.rtLocalXYZ = MakeChild(rootRt, "RtLocalXYZ");
            p.rtBothApAndLp = MakeChild(rootRt, "RtBothApAndLp");
            p.rtTransformLocalPos = MakeChild(rootRt, "RtTransformLocalPos");
            p.rtTransformAndAp = MakeChild(rootRt, "RtTransformAndAp");
            p.rtApOnly = MakeChild(rootRt, "RtApOnly");

            var c = NewController("AnimatorRectTransform.controller");
            var clip = new AnimationClip { name = "Anim" };

            // 1. RectTransform m_LocalPosition.x/.y only (no m_AnchoredPosition, no .z).
            clip.SetCurve("RtLocalXYOnly", typeof(RectTransform), "m_LocalPosition.x", AnimationCurve.Linear(0f, 150f, 1f, 250f));
            clip.SetCurve("RtLocalXYOnly", typeof(RectTransform), "m_LocalPosition.y", AnimationCurve.Linear(0f, -30f, 1f, -50f));

            // 2. RectTransform m_LocalPosition.x/.y/.z (Timeline Pos Z recording without anchoredPosition).
            clip.SetCurve("RtLocalXYZ", typeof(RectTransform), "m_LocalPosition.x", AnimationCurve.Linear(0f, 150f, 1f, 250f));
            clip.SetCurve("RtLocalXYZ", typeof(RectTransform), "m_LocalPosition.y", AnimationCurve.Linear(0f, -30f, 1f, -50f));
            clip.SetCurve("RtLocalXYZ", typeof(RectTransform), "m_LocalPosition.z", AnimationCurve.Linear(0f, 40f, 1f, 80f));

            // 3. RectTransform m_AnchoredPosition.x/.y AND m_LocalPosition.x/.y/.z (Timeline recording with both).
            clip.SetCurve("RtBothApAndLp", typeof(RectTransform), "m_AnchoredPosition.x", AnimationCurve.Linear(0f, -16f, 1f, 300f));
            clip.SetCurve("RtBothApAndLp", typeof(RectTransform), "m_AnchoredPosition.y", AnimationCurve.Linear(0f, -7f, 1f, -50f));
            clip.SetCurve("RtBothApAndLp", typeof(RectTransform), "m_LocalPosition.x", AnimationCurve.Linear(0f, 1992f, 1f, 3284f));
            clip.SetCurve("RtBothApAndLp", typeof(RectTransform), "m_LocalPosition.y", AnimationCurve.Linear(0f, -392f, 1f, -396f));
            clip.SetCurve("RtBothApAndLp", typeof(RectTransform), "m_LocalPosition.z", AnimationCurve.Linear(0f, -130f, 1f, -85f));

            // 4. Transform m_LocalPosition.x/.y/.z targeting a RectTransform GameObject.
            clip.SetCurve("RtTransformLocalPos", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Linear(0f, 150f, 1f, 250f));
            clip.SetCurve("RtTransformLocalPos", typeof(Transform), "m_LocalPosition.y", AnimationCurve.Linear(0f, -30f, 1f, -50f));
            clip.SetCurve("RtTransformLocalPos", typeof(Transform), "m_LocalPosition.z", AnimationCurve.Linear(0f, 40f, 1f, 80f));

            // 5. Transform m_LocalPosition.x/.y/.z AND RectTransform m_AnchoredPosition.x/.y on the same GameObject.
            clip.SetCurve("RtTransformAndAp", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Linear(0f, 1992f, 1f, 3284f));
            clip.SetCurve("RtTransformAndAp", typeof(Transform), "m_LocalPosition.y", AnimationCurve.Linear(0f, -392f, 1f, -396f));
            clip.SetCurve("RtTransformAndAp", typeof(Transform), "m_LocalPosition.z", AnimationCurve.Linear(0f, -130f, 1f, -85f));
            clip.SetCurve("RtTransformAndAp", typeof(RectTransform), "m_AnchoredPosition.x", AnimationCurve.Linear(0f, -16f, 1f, 300f));
            clip.SetCurve("RtTransformAndAp", typeof(RectTransform), "m_AnchoredPosition.y", AnimationCurve.Linear(0f, -7f, 1f, -50f));

            // 6. Control: RectTransform m_AnchoredPosition.x/.y + m_LocalPosition.z only.
            clip.SetCurve("RtApOnly", typeof(RectTransform), "m_AnchoredPosition.x", AnimationCurve.Linear(0f, -16f, 1f, 300f));
            clip.SetCurve("RtApOnly", typeof(RectTransform), "m_AnchoredPosition.y", AnimationCurve.Linear(0f, -7f, 1f, -50f));
            clip.SetCurve("RtApOnly", typeof(RectTransform), "m_LocalPosition.z", AnimationCurve.Linear(0f, -130f, 1f, -85f));

            AssetDatabase.AddObjectToAsset(clip, c);
            c.layers[0].stateMachine.AddState("Anim").motion = clip;

            var a = rootGo.AddComponent<Animator>();
            a.runtimeAnimatorController = c;
            a.cullingMode = AnimatorCullingMode.AlwaysAnimate;
            p.actor = a;
        }
    }
}
