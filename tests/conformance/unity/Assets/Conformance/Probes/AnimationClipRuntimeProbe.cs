using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("animation-clip-runtime")]
    public class AnimationClipRuntimeProbe : Probe
    {
        public float animFloat = 5f;
        int evCalls;

        public override int Frames { get { return 4; } }

        void SampleEv() { evCalls++; }

        protected override void Step()
        {
            if (Frame != 0) return;

            var child = new GameObject("Child");
            child.transform.SetParent(transform, false);
            var grand = new GameObject("Grand");
            grand.transform.SetParent(child.transform, false);
            var refObj = new GameObject("RefObj");
            refObj.transform.SetParent(transform, false);

            // 1. Defaults on new AnimationClip()
            var clip = new AnimationClip();
            Conf.Begin("defaults");
            Conf.Add("len", Conf.F(clip.length));
            Conf.Add("fps", Conf.F(clip.frameRate));
            Conf.Add("wrap", (int)clip.wrapMode);
            Conf.Add("leg", Conf.B(clip.legacy));
            Conf.Add("empty", Conf.B(clip.empty));
            Conf.Add("rootT", Conf.B(clip.hasGenericRootTransform));
            Conf.Add("rootC", Conf.B(clip.hasRootCurves));
            Conf.Add("motC", Conf.B(clip.hasMotionCurves));
            Conf.Add("evN", clip.events.Length);
            Conf.End();

            clip.legacy = true;
            clip.frameRate = 30f;
            clip.wrapMode = WrapMode.Loop;
            Conf.Begin("props");
            Conf.Add("fps", Conf.F(clip.frameRate));
            Conf.Add("wrap", (int)clip.wrapMode);
            Conf.Add("leg", Conf.B(clip.legacy));
            Conf.End();

            // 2. SetCurve partial Transform position + curve mutation isolation
            var posX = AnimationCurve.Linear(0f, 1f, 0.5f, 5f);
            clip.SetCurve("", typeof(Transform), "localPosition.x", posX);
            posX.AddKey(0.25f, 99f); // mutate source curve after SetCurve

            Conf.Begin("afterPosX");
            Conf.Add("len", Conf.F(clip.length));
            Conf.Add("empty", Conf.B(clip.empty));
            Conf.Add("rootT", Conf.B(clip.hasGenericRootTransform));
            Conf.Add("rootC", Conf.B(clip.hasRootCurves));
            Conf.End();

            transform.localPosition = new Vector3(0f, 7f, 9f);
            clip.SampleAnimation(gameObject, 0.25f);
            Conf.Begin("samplePartialPos");
            Conf.Add("x", Conf.P(transform.localPosition.x));
            Conf.Add("y", Conf.P(transform.localPosition.y));
            Conf.Add("z", Conf.P(transform.localPosition.z));
            Conf.End();

            // 3. Scale, child Euler, grandchild m_IsActive, MonoBehaviour field
            clip.SetCurve("", typeof(Transform), "localScale.x", AnimationCurve.Linear(0f, 1f, 0.5f, 3f));
            clip.SetCurve("", typeof(Transform), "localScale.y", AnimationCurve.Constant(0f, 0.5f, 2f));
            clip.SetCurve("", typeof(Transform), "localScale.z", AnimationCurve.Constant(0f, 0.5f, 4f));
            clip.SetCurve("Child", typeof(Transform), "localEulerAnglesRaw.z", AnimationCurve.Linear(0f, 0f, 0.5f, 90f));
            clip.SetCurve("Child/Grand", typeof(GameObject), "m_IsActive", new AnimationCurve(
                new Keyframe(0f, 1f, float.PositiveInfinity, float.PositiveInfinity),
                new Keyframe(0.25f, 0f, float.PositiveInfinity, float.PositiveInfinity)));
            clip.SetCurve("", typeof(AnimationClipRuntimeProbe), "animFloat", AnimationCurve.Linear(0f, 10f, 0.5f, 20f));

            clip.SampleAnimation(gameObject, 0.125f);
            Conf.Begin("sampleMulti0");
            Conf.Add("sx", Conf.P(transform.localScale.x));
            Conf.Add("sy", Conf.P(transform.localScale.y));
            Conf.Add("sz", Conf.P(transform.localScale.z));
            Conf.Add("cz", Conf.P(child.transform.localEulerAngles.z));
            Conf.Add("gAct", Conf.B(grand.activeSelf));
            Conf.Add("af", Conf.P(animFloat));
            Conf.End();

            clip.SampleAnimation(gameObject, 0.25f);
            Conf.Begin("sampleMulti1");
            Conf.Add("sx", Conf.P(transform.localScale.x));
            Conf.Add("cz", Conf.P(child.transform.localEulerAngles.z));
            Conf.Add("gAct", Conf.B(grand.activeSelf));
            Conf.Add("af", Conf.P(animFloat));
            Conf.End();

            // 4. Quaternion curves + EnsureQuaternionContinuity
            var qClip = new AnimationClip { legacy = true, wrapMode = WrapMode.Once };
            // Key 0: identity (0,0,0,1). Key 1: 90 deg around Z negated -> (0, 0, -sin45, -cos45)
            float s45 = Mathf.Sin(Mathf.PI * 0.25f);
            float c45 = Mathf.Cos(Mathf.PI * 0.25f);
            qClip.SetCurve("", typeof(Transform), "localRotation.x", AnimationCurve.Linear(0f, 0f, 1f, 0f));
            qClip.SetCurve("", typeof(Transform), "localRotation.y", AnimationCurve.Linear(0f, 0f, 1f, 0f));
            qClip.SetCurve("", typeof(Transform), "localRotation.z", AnimationCurve.Linear(0f, 0f, 1f, -s45));
            qClip.SetCurve("", typeof(Transform), "localRotation.w", AnimationCurve.Linear(0f, 1f, 1f, -c45));

            qClip.SampleAnimation(gameObject, 0.5f);
            float ezBefore = transform.localEulerAngles.z;
            qClip.EnsureQuaternionContinuity();
            qClip.SampleAnimation(gameObject, 0.5f);
            float ezAfter = transform.localEulerAngles.z;
            Conf.Begin("quatCont");
            Conf.Add("before", Conf.P(ezBefore));
            Conf.Add("after", Conf.P(ezAfter));
            Conf.End();

            // 4b. EnsureQuaternionContinuity with 4 unevenly-spaced keys (t = 0, 0.2, 0.7, 1.0) and a flip on key 2
            var qUneven = new AnimationClip { legacy = true, wrapMode = WrapMode.Once };
            Quaternion u0 = Quaternion.Euler(0f, 0f, 0f);
            Quaternion u1 = Quaternion.Euler(0f, 0f, 30f);
            Quaternion u2 = Quaternion.Euler(0f, 0f, 120f);
            u2 = new Quaternion(-u2.x, -u2.y, -u2.z, -u2.w); // negated hemisphere
            Quaternion u3 = Quaternion.Euler(0f, 0f, 150f);
            float[] ut = { 0f, 0.2f, 0.7f, 1.0f };
            Quaternion[] uq = { u0, u1, u2, u3 };
            string[] qProps = { "localRotation.x", "localRotation.y", "localRotation.z", "localRotation.w" };
            for (int c = 0; c < 4; c++)
            {
                var kfs = new Keyframe[4];
                for (int i = 0; i < 4; i++)
                    kfs[i] = new Keyframe(ut[i], uq[i][c], 0f, 0f);
                qUneven.SetCurve("", typeof(Transform), qProps[c], new AnimationCurve(kfs));
            }
            qUneven.EnsureQuaternionContinuity();
            qUneven.SampleAnimation(gameObject, 0.1f);
            float u10 = transform.localEulerAngles.z;
            qUneven.SampleAnimation(gameObject, 0.45f);
            float u45 = transform.localEulerAngles.z;
            qUneven.SampleAnimation(gameObject, 0.85f);
            float u85 = transform.localEulerAngles.z;
            Conf.Begin("quatUneven");
            Conf.Add("z10", Conf.P(u10));
            Conf.Add("z45", Conf.P(u45));
            Conf.Add("z85", Conf.P(u85));
            Conf.End();

            // 4c. EnsureQuaternionContinuity when NO hemisphere flip occurs (does it still recompute tangents?)
            var qNoFlip = new AnimationClip { legacy = true, wrapMode = WrapMode.Once };
            Quaternion nf0 = Quaternion.Euler(0f, 0f, 0f);
            Quaternion nf1 = Quaternion.Euler(0f, 0f, 30f);
            Quaternion nf2 = Quaternion.Euler(0f, 0f, 120f);
            float[] nft = { 0f, 0.2f, 1.0f };
            Quaternion[] nfq = { nf0, nf1, nf2 };
            for (int c = 0; c < 4; c++)
            {
                var kfs = new Keyframe[3];
                for (int i = 0; i < 3; i++)
                    kfs[i] = new Keyframe(nft[i], nfq[i][c], 0f, 0f);
                qNoFlip.SetCurve("", typeof(Transform), qProps[c], new AnimationCurve(kfs));
            }
            qNoFlip.SampleAnimation(gameObject, 0.1f);
            float nfBefore = transform.localEulerAngles.z;
            qNoFlip.EnsureQuaternionContinuity();
            qNoFlip.SampleAnimation(gameObject, 0.1f);
            float nfAfter10 = transform.localEulerAngles.z;
            qNoFlip.SampleAnimation(gameObject, 0.6f);
            float nfAfter60 = transform.localEulerAngles.z;
            Conf.Begin("quatNoFlip");
            Conf.Add("b10", Conf.P(nfBefore));
            Conf.Add("a10", Conf.P(nfAfter10));
            Conf.Add("a60", Conf.P(nfAfter60));
            Conf.End();

            // 5. Overwrite and remove curve with null
            var ovClip = new AnimationClip { legacy = true };
            ovClip.SetCurve("", typeof(Transform), "localPosition.x", AnimationCurve.Linear(0f, 0f, 1f, 10f));
            ovClip.SetCurve("", typeof(Transform), "localPosition.x", AnimationCurve.Linear(0f, 2f, 0.5f, 6f));
            float ovLen = ovClip.length;
            ovClip.SampleAnimation(gameObject, 0.25f);
            float ovX = transform.localPosition.x;
            ovClip.SetCurve("", typeof(Transform), "m_LocalPosition", null);
            Conf.Begin("overwriteNull");
            Conf.Add("len", Conf.F(ovLen));
            Conf.Add("x", Conf.P(ovX));
            Conf.Add("afterLen", Conf.F(ovClip.length));
            Conf.Add("afterEmpty", Conf.B(ovClip.empty));
            Conf.End();

            // 6. AddEvent & events get/set (sorting + all fields)
            var evClip = new AnimationClip { legacy = true, wrapMode = WrapMode.Once };
            evClip.SetCurve("", typeof(Transform), "localPosition.x", AnimationCurve.Linear(0f, 0f, 0.5f, 4f));
            evClip.AddEvent(new AnimationEvent { time = 0.4f, functionName = "SampleEv", stringParameter = "b", floatParameter = 2.5f, intParameter = 2, objectReferenceParameter = refObj });
            evClip.AddEvent(new AnimationEvent { time = 0.1f, functionName = "SampleEv", stringParameter = "a", floatParameter = 1.25f, intParameter = 1 });
            AnimationEvent[] got = evClip.events;
            Conf.Begin("addEvents");
            Conf.Add("n", got.Length);
            Conf.Add("t0", Conf.F(got[0].time));
            Conf.Add("s0", got[0].stringParameter);
            Conf.Add("f0", Conf.F(got[0].floatParameter));
            Conf.Add("i0", got[0].intParameter);
            Conf.Add("o0", Conf.B(got[0].objectReferenceParameter == null));
            Conf.Add("t1", Conf.F(got[1].time));
            Conf.Add("s1", got[1].stringParameter);
            Conf.Add("o1", Conf.B(got[1].objectReferenceParameter == refObj));
            Conf.End();

            evClip.events = new[] {
                new AnimationEvent { time = 0.3f, functionName = "SampleEv", stringParameter = "y", intParameter = 9 },
                new AnimationEvent { time = 0.05f, functionName = "SampleEv", stringParameter = "x", intParameter = 7 },
            };
            AnimationEvent[] got2 = evClip.events;
            Conf.Begin("setEvents");
            Conf.Add("n", got2.Length);
            Conf.Add("t0", Conf.F(got2[0].time));
            Conf.Add("s0", got2[0].stringParameter);
            Conf.Add("i0", got2[0].intParameter);
            Conf.Add("t1", Conf.F(got2[1].time));
            Conf.Add("s1", got2[1].stringParameter);
            Conf.End();

            // 7. SampleAnimation wrap modes + no events + non-legacy + inactive GO
            var sClip = new AnimationClip { legacy = true };
            sClip.SetCurve("", typeof(Transform), "localPosition.x", AnimationCurve.Linear(0f, 0f, 0.5f, 4f));
            sClip.AddEvent(new AnimationEvent { time = 0.25f, functionName = "SampleEv" });

            WrapMode[] modes = { WrapMode.Once, WrapMode.Loop, WrapMode.PingPong, WrapMode.ClampForever };
            foreach (WrapMode wm in modes)
            {
                sClip.wrapMode = wm;
                sClip.SampleAnimation(gameObject, -0.125f);
                float xm = transform.localPosition.x;
                sClip.SampleAnimation(gameObject, 0.25f);
                float x0 = transform.localPosition.x;
                sClip.SampleAnimation(gameObject, 0.625f);
                float xp = transform.localPosition.x;
                Conf.Line("sampleWrap wm=" + (int)wm + " xm=" + Conf.P(xm) + " x0=" + Conf.P(x0) + " xp=" + Conf.P(xp));
            }
            Conf.Line("sampleEvCalls " + evCalls);

            // Legacy clip SampleAnimation on an inactive GameObject (without Animation component)
            var inactClip = new AnimationClip { legacy = true, wrapMode = WrapMode.Once };
            inactClip.SetCurve("", typeof(Transform), "localPosition.x", AnimationCurve.Linear(0f, 2f, 0.5f, 6f));
            var inact = new GameObject("Inact");
            inact.SetActive(false);
            inact.transform.SetParent(transform, false);
            inactClip.SampleAnimation(inact, 0.25f);
            Conf.Line("sampleInact x=" + Conf.P(inact.transform.localPosition.x));

            // 8. ClearCurves (does it keep events?)
            evClip.ClearCurves();
            Conf.Begin("clearCurves");
            Conf.Add("len", Conf.F(evClip.length));
            Conf.Add("empty", Conf.B(evClip.empty));
            Conf.Add("evN", evClip.events.Length);
            Conf.End();

            evClip.events = new AnimationEvent[0];
            Conf.Line("clearEvents n=" + evClip.events.Length + " empty=" + Conf.B(evClip.empty));

            // 9. Non-legacy clip: AddEvent, ClearCurves, EnsureQuaternionContinuity
            var nonLeg = new AnimationClip { legacy = false };
            nonLeg.AddEvent(new AnimationEvent { time = 0.2f, functionName = "SampleEv", intParameter = 42 });
            nonLeg.ClearCurves();
            nonLeg.EnsureQuaternionContinuity();
            Conf.Begin("nonLegacy");
            Conf.Add("evN", nonLeg.events.Length);
            Conf.Add("len", Conf.F(nonLeg.length));
            Conf.Add("empty", Conf.B(nonLeg.empty));
            Conf.End();

            Finish();
        }
    }
}
