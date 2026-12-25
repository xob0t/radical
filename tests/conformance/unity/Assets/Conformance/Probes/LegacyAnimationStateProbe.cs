using System.Collections;
using System.Collections.Generic;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("legacy-animation-state")]
    public class LegacyAnimationStateProbe : Probe
    {
        public override int Frames { get { return 120; } }

        // Shared helpers
        static AnimationClip MakePosXClip(string name, float x0, float x1, float len, WrapMode wrap = WrapMode.Once, float fps = 8f)
        {
            var clip = new AnimationClip { name = name, legacy = true, frameRate = fps, wrapMode = wrap };
            clip.SetCurve("", typeof(Transform), "localPosition.x", AnimationCurve.Linear(0f, x0, len, x1));
            return clip;
        }

        static AnimationClip MakeConstPosClip(string name, float x, float y, bool setY, float len, WrapMode wrap = WrapMode.Loop)
        {
            var clip = new AnimationClip { name = name, legacy = true, frameRate = 8f, wrapMode = wrap };
            clip.SetCurve("", typeof(Transform), "localPosition.x", AnimationCurve.Constant(0f, len, x));
            if (setY)
                clip.SetCurve("", typeof(Transform), "localPosition.y", AnimationCurve.Constant(0f, len, y));
            return clip;
        }

        static string StateSummary(Animation anim)
        {
            var parts = new List<string>();
            foreach (AnimationState s in anim)
                parts.Add(s.name + ":" + (s.clip != null ? s.clip.name : "null"));
            return string.Join(",", parts.ToArray());
        }

        // ---- Case: clips ----
        void RunClipsCase()
        {
            var go = new GameObject("ClipsTarget");
            go.transform.SetParent(transform, false);
            var anim = go.AddComponent<Animation>();

            Conf.Begin("defaults");
            Conf.Add("auto", Conf.B(anim.playAutomatically));
            Conf.Add("wrap", (int)anim.wrapMode);
            Conf.Add("phys", Conf.B(anim.animatePhysics));
            Conf.Add("umode", (int)anim.updateMode);
            Conf.Add("cull", (int)anim.cullingType);
            Conf.Add("playing", Conf.B(anim.isPlaying));
            Conf.Add("clipNull", Conf.B(anim.clip == null));
            Conf.Add("count", anim.GetClipCount());
            Conf.End();

            anim.playAutomatically = false;

            var clipA = MakePosXClip("ClipA", 0f, 8f, 1f, WrapMode.Once, 8f);
            var clipB = MakePosXClip("ClipB", 10f, 20f, 0.5f, WrapMode.Loop, 8f);

            // Add with same name as clip vs alias name
            anim.AddClip(clipA, "ClipA");
            anim.AddClip(clipA, "alpha");
            anim.AddClip(clipA, "alpha2");
            Conf.Begin("add2");
            Conf.Add("count", anim.GetClipCount());
            Conf.Add("getSame", Conf.B(anim.GetClip("ClipA") == clipA));
            Conf.Add("getA", Conf.B(anim.GetClip("alpha") == clipA));
            Conf.Add("getA2", Conf.B(anim.GetClip("alpha2") == clipA));
            Conf.Add("getMiss", Conf.B(anim.GetClip("missing") == null));
            Conf.Add("idxMiss", Conf.B(anim["missing"] == null));
            Conf.Add("clipNull", Conf.B(anim.clip == null));
            Conf.Add("len", Conf.F(anim["alpha"].length));
            Conf.Add("wrap", (int)anim["alpha"].wrapMode);
            Conf.Add("iter", StateSummary(anim));
            Conf.End();

            // Overwrite existing name
            anim.AddClip(clipB, "alpha");
            Conf.Begin("overwrite");
            Conf.Add("count", anim.GetClipCount());
            Conf.Add("getA", anim.GetClip("alpha") != null ? anim.GetClip("alpha").name : "null");
            Conf.Add("len", Conf.F(anim["alpha"].length));
            Conf.Add("wrap", (int)anim["alpha"].wrapMode);
            Conf.End();

            // Sub-clip slicing: frames 2..6 of 8fps 1s clip => t in [0.25, 0.75], x in [2, 6]
            anim.AddClip(clipA, "sub", 2, 6, false);
            anim.AddClip(clipA, "subLoop", 2, 6, true);
            AnimationState sub = anim["sub"];
            AnimationState subLoop = anim["subLoop"];
            sub.enabled = true; sub.weight = 1f; sub.time = 0f;
            anim.Sample();
            float subX0 = go.transform.localPosition.x;
            sub.time = sub.length;
            anim.Sample();
            float subX1 = go.transform.localPosition.x;
            sub.enabled = false;

            subLoop.enabled = true; subLoop.weight = 1f; subLoop.time = 0f;
            anim.Sample();
            float subLX0 = go.transform.localPosition.x;
            subLoop.time = 0.5f;
            anim.Sample();
            float subLXMid = go.transform.localPosition.x;
            subLoop.time = subLoop.length;
            anim.Sample();
            float subLXEnd = go.transform.localPosition.x;
            subLoop.enabled = false;

            Conf.Begin("subclip");
            Conf.Add("len", Conf.F(sub.length));
            Conf.Add("x0", Conf.P(subX0));
            Conf.Add("x1", Conf.P(subX1));
            Conf.Add("loopLen", Conf.F(subLoop.length));
            Conf.Add("lx0", Conf.P(subLX0));
            Conf.Add("lxMid", Conf.P(subLXMid));
            Conf.Add("lxEnd", Conf.P(subLXEnd));
            Conf.End();

            // Default clip setter
            var clipC = MakePosXClip("ClipC", 3f, 5f, 0.5f, WrapMode.Once, 8f);
            anim.clip = clipC;
            Conf.Begin("setclip");
            Conf.Add("name", anim.clip != null ? anim.clip.name : "null");
            Conf.Add("count", anim.GetClipCount());
            Conf.Add("hasC", Conf.B(anim["ClipC"] != null));
            Conf.End();

            anim.clip = null;
            Conf.Begin("clearclip");
            Conf.Add("isNull", Conf.B(anim.clip == null));
            Conf.Add("count", anim.GetClipCount());
            Conf.Add("hasC", Conf.B(anim["ClipC"] != null));
            Conf.End();

            // Rename state
            AnimationState st = anim["alpha2"];
            st.name = "renamed";
            Conf.Begin("rename");
            Conf.Add("stName", st.name);
            Conf.Add("oldNull", Conf.B(anim["alpha2"] == null));
            Conf.Add("newSame", Conf.B(anim["renamed"] == st));
            Conf.End();

            // Remove by name (existing unrenamed state and renamed state)
            AnimationState stAlpha = anim["alpha"];
            anim.RemoveClip("alpha");
            Conf.Begin("removeAlpha");
            Conf.Add("stNull", Conf.B(stAlpha == null));
            Conf.Add("lookupNull", Conf.B(anim["alpha"] == null));
            Conf.Add("count", anim.GetClipCount());
            Conf.End();

            anim.RemoveClip("renamed");
            Conf.Begin("removeName");
            Conf.Add("stNull", Conf.B(st == null));
            Conf.Add("lookupNull", Conf.B(anim["renamed"] == null));
            Conf.Add("count", anim.GetClipCount());
            Conf.End();

            // Remove by clip (same-name state referencing clipB directly, plus alias clone)
            anim.AddClip(clipB, "ClipB");
            anim.AddClip(clipB, "bCopy");
            anim.clip = clipB;
            int beforeRm = anim.GetClipCount();
            anim.RemoveClip(clipB);
            Conf.Begin("removeClip");
            Conf.Add("before", beforeRm);
            Conf.Add("after", anim.GetClipCount());
            Conf.Add("sameNull", Conf.B(anim["ClipB"] == null));
            Conf.Add("bCopyNull", Conf.B(anim["bCopy"] == null));
            Conf.Add("defNull", Conf.B(anim.clip == null));
            Conf.End();

            Destroy(go);
            Finish();
        }

        // ---- Case: playback ----
        GameObject pbGo;
        Animation pbAnim;
        Animation pbAuto;
        Animation pbPhys;
        int pbEventCount;
        float savedFixedDt;

        void PbEv(int id) { pbEventCount++; Conf.Line("pbev " + Frame + " " + id); }

        void StepPlayback()
        {
            if (Frame == 0)
            {
                savedFixedDt = Time.fixedDeltaTime;
                Time.fixedDeltaTime = 0.0625f;

                // Auto-play on activation
                var autoGo = new GameObject("AutoGo");
                autoGo.SetActive(false);
                autoGo.transform.SetParent(transform, false);
                pbAuto = autoGo.AddComponent<Animation>();
                var autoClip = MakePosXClip("Auto", 0f, 4f, 0.5f, WrapMode.Loop);
                pbAuto.AddClip(autoClip, "Auto");
                pbAuto.clip = autoClip;
                pbAuto.playAutomatically = true;
                bool beforeAct = pbAuto.isPlaying;
                autoGo.SetActive(true);
                bool afterAct = pbAuto.isPlaying;
                Conf.Line("auto " + Conf.B(beforeAct) + " " + Conf.B(afterAct));

                // Main playback object (attached to this GO so events fire on this probe)
                pbGo = gameObject;
                pbAnim = pbGo.AddComponent<Animation>();
                pbAnim.playAutomatically = false;
                var c1 = MakePosXClip("C1", 0f, 8f, 0.5f, WrapMode.Once);
                c1.AddEvent(new AnimationEvent { time = 0.25f, functionName = "PbEv", intParameter = 1 });
                var c2 = MakePosXClip("C2", 10f, 18f, 0.5f, WrapMode.Loop);
                pbAnim.AddClip(c1, "C1");
                pbAnim.AddClip(c2, "C2");
                pbAnim["C2"].layer = 1;

                // Play default when clip == null
                bool playNull = pbAnim.Play();
                pbAnim.clip = c1;

                // Sample() manually without Play() and without firing events
                pbAnim["C1"].enabled = true;
                pbAnim["C1"].weight = 1f;
                pbAnim["C1"].time = 0.25f;
                pbAnim.Sample();
                float sampleX = transform.localPosition.x;
                float sampleT = pbAnim["C1"].time;
                pbAnim.Stop();
                Conf.Line("sample playNull=" + Conf.B(playNull) + " x=" + Conf.P(sampleX) +
                          " t=" + Conf.F(sampleT) + " ev=" + pbEventCount +
                          " playing=" + Conf.B(pbAnim.isPlaying));

                // Play C1 (layer 0) and C2 (layer 1)
                bool p1 = pbAnim.Play("C1", PlayMode.StopSameLayer);
                bool p2 = pbAnim.Play("C2", PlayMode.StopSameLayer);
                Conf.Line("start p1=" + Conf.B(p1) + " p2=" + Conf.B(p2) +
                          " isP=" + Conf.B(pbAnim.isPlaying) +
                          " c1=" + Conf.B(pbAnim.IsPlaying("C1")) +
                          " c2=" + Conf.B(pbAnim.IsPlaying("C2")));

                // AnimatePhysics object
                var physGo = new GameObject("PhysGo");
                physGo.transform.SetParent(transform, false);
                pbPhys = physGo.AddComponent<Animation>();
                pbPhys.playAutomatically = false;
                pbPhys.animatePhysics = true;
                var pClip = MakePosXClip("P", 0f, 16f, 1f, WrapMode.Loop);
                pbPhys.AddClip(pClip, "P");
                pbPhys.Play("P");
                Conf.Line("physProps phys=" + Conf.B(pbPhys.animatePhysics) + " umode=" + (int)pbPhys.updateMode);
                pbPhys.updateMode = AnimationUpdateMode.Normal;
                bool physAfterNormal = pbPhys.animatePhysics;
                pbPhys.updateMode = AnimationUpdateMode.Fixed;
                bool physAfterFixed = pbPhys.animatePhysics;
                pbPhys.cullingType = AnimationCullingType.BasedOnRenderers;
                bool onlyVis = pbPhys.animateOnlyIfVisible;
                pbPhys.animateOnlyIfVisible = false;
                int cullAfter = (int)pbPhys.cullingType;
                Conf.Line("props " + Conf.B(physAfterNormal) + " " + Conf.B(physAfterFixed) + " " +
                          Conf.B(onlyVis) + " " + cullAfter);
            }
            else if (Frame == 2)
            {
                // Play C1 again while already playing: does time reset or keep?
                pbAnim["C1"].weight = 0.4f;
                float tBefore = pbAnim["C1"].time;
                bool pAgain = pbAnim.Play("C1", PlayMode.StopSameLayer);
                Conf.Line("playAgain ok=" + Conf.B(pAgain) + " tBefore=" + Conf.F(tBefore) +
                          " tAfter=" + Conf.F(pbAnim["C1"].time) +
                          " wAfter=" + Conf.F(pbAnim["C1"].weight) +
                          " c2=" + Conf.B(pbAnim.IsPlaying("C2")));
            }
            else if (Frame == 3)
            {
                // Rewind named vs Stop named
                pbAnim.Rewind("C1");
                Conf.Line("rewindC1 t=" + Conf.F(pbAnim["C1"].time) + " en=" + Conf.B(pbAnim["C1"].enabled) +
                          " c2t=" + Conf.F(pbAnim["C2"].time));
                pbAnim.Stop("C2");
                Conf.Line("stopC2 c1=" + Conf.B(pbAnim.IsPlaying("C1")) +
                          " c2=" + Conf.B(pbAnim.IsPlaying("C2")) +
                          " c2t=" + Conf.F(pbAnim["C2"].time));
            }
            else if (Frame == 5)
            {
                // Disable Animation component while playing
                pbAnim.Play("C2", PlayMode.StopAll);
                bool beforeDis = pbAnim.isPlaying;
                pbAnim.enabled = false;
                bool afterDis = pbAnim.isPlaying;
                bool playWhileDis = pbAnim.Play("C1");
                Conf.Line("disable before=" + Conf.B(beforeDis) + " after=" + Conf.B(afterDis) +
                          " playWhileDis=" + Conf.B(playWhileDis));
            }
            else if (Frame == 6)
            {
                Conf.Line("stillDis isP=" + Conf.B(pbAnim.isPlaying) + " c2=" + Conf.B(pbAnim["C2"].enabled));
                pbAnim.enabled = true;
                Conf.Line("reenable isP=" + Conf.B(pbAnim.isPlaying) + " c2=" + Conf.B(pbAnim["C2"].enabled));
                // Also test auto-play re-enable on pbAuto
                pbAuto.enabled = false;
                bool autoAfterDis = pbAuto.isPlaying;
                pbAuto.enabled = true;
                bool autoAfterReen = pbAuto.isPlaying;
                Conf.Line("autoToggle dis=" + Conf.B(autoAfterDis) + " reen=" + Conf.B(autoAfterReen));
            }
            else if (Frame == 7)
            {
                // Test inactive GameObject
                bool autoBeforeDeact = pbAuto.isPlaying;
                pbAuto.gameObject.SetActive(false);
                bool autoAfterDeact = pbAuto.isPlaying;
                bool playInactive = pbAuto.Play("Auto");
                pbAuto.gameObject.SetActive(true);
                bool autoAfterReact = pbAuto.isPlaying;
                Conf.Line("activeToggle before=" + Conf.B(autoBeforeDeact) + " deact=" + Conf.B(autoAfterDeact) +
                          " playInact=" + Conf.B(playInactive) + " react=" + Conf.B(autoAfterReact));

                // Direct state.enabled toggle without Play()
                pbAnim.Stop();
                pbAnim["C1"].time = 0.125f;
                pbAnim["C1"].weight = 1f;
                pbAnim["C1"].enabled = true;
                Conf.Line("directEn isP=" + Conf.B(pbAnim.isPlaying) + " t=" + Conf.F(pbAnim["C1"].time));
            }
            else if (Frame == 9)
            {
                pbAnim["C1"].enabled = false;
                Conf.Line("directDis isP=" + Conf.B(pbAnim.isPlaying) + " t=" + Conf.F(pbAnim["C1"].time));
                pbAnim["C1"].enabled = true;
            }
            else if (Frame == 11)
            {
                Time.fixedDeltaTime = savedFixedDt;
                Finish();
            }
        }

        // ---- Case: wrap-speed ----
        Animation wsAnim;
        GameObject wsRefObj;
        int wsPhase;
        int wsPhaseFrame;

        void WsEv(AnimationEvent e)
        {
            Conf.Begin("wsev");
            Conf.Add("p", wsPhase);
            Conf.Add("f", wsPhaseFrame);
            Conf.Add("t", Conf.F(e.time));
            Conf.Add("s", e.stringParameter);
            Conf.Add("fl", Conf.F(e.floatParameter));
            Conf.Add("i", e.intParameter);
            Conf.Add("obj", Conf.B(e.objectReferenceParameter == wsRefObj));
            Conf.Add("leg", Conf.B(e.isFiredByLegacy));
            Conf.Add("anm", Conf.B(e.isFiredByAnimator));
            Conf.Add("st", e.animationState != null ? e.animationState.name : "null");
            Conf.End();
        }

        void StartWsPhase(int phase)
        {
            wsPhase = phase;
            wsPhaseFrame = 0;
            wsAnim.Stop();
            transform.localPosition = Vector3.zero;
            AnimationState s = wsAnim["W"];
            s.speed = 1f;
            s.time = 0f;
            wsAnim.wrapMode = WrapMode.Default;

            switch (phase)
            {
                case 0: // Once forward (len 0.5, dt 0.125 -> 4 steps)
                    s.wrapMode = WrapMode.Once;
                    wsAnim.Play("W");
                    break;
                case 1: // Once reverse from length
                    s.wrapMode = WrapMode.Once;
                    s.speed = -1f;
                    wsAnim.Play("W");
                    s.time = s.length;
                    break;
                case 2: // Once reverse from 0
                    s.wrapMode = WrapMode.Once;
                    s.speed = -1f;
                    wsAnim.Play("W");
                    s.time = 0f;
                    break;
                case 3: // Loop forward (speed 2 -> 2 steps per loop)
                    s.wrapMode = WrapMode.Loop;
                    s.speed = 2f;
                    wsAnim.Play("W");
                    break;
                case 4: // Loop reverse (speed -2 from 0.5)
                    s.wrapMode = WrapMode.Loop;
                    s.speed = -2f;
                    wsAnim.Play("W");
                    s.time = 0.5f;
                    break;
                case 5: // PingPong forward (speed 2)
                    s.wrapMode = WrapMode.PingPong;
                    s.speed = 2f;
                    wsAnim.Play("W");
                    break;
                case 6: // PingPong reverse (speed -2 from 0.5)
                    s.wrapMode = WrapMode.PingPong;
                    s.speed = -2f;
                    wsAnim.Play("W");
                    s.time = 0.5f;
                    break;
                case 7: // ClampForever forward (speed 2)
                    s.wrapMode = WrapMode.ClampForever;
                    s.speed = 2f;
                    wsAnim.Play("W");
                    break;
                case 8: // ClampForever reverse (speed -2 from 0.25)
                    s.wrapMode = WrapMode.ClampForever;
                    s.speed = -2f;
                    wsAnim.Play("W");
                    s.time = 0.25f;
                    break;
                case 9: // anim.wrapMode = Loop sets existing states, then Default falls back to clip.wrapMode
                    wsAnim.wrapMode = WrapMode.Loop;
                    Conf.Line("animWrapPropagated " + (int)s.wrapMode);
                    s.wrapMode = WrapMode.Default;
                    s.speed = 2f;
                    wsAnim.Play("W");
                    break;
                case 10: // speed = 0 + normalizedTime/normalizedSpeed + zero-length clip
                    s.wrapMode = WrapMode.Loop;
                    s.normalizedSpeed = 0f;
                    wsAnim.Play("W");
                    s.normalizedTime = 0.5f;
                    AnimationState z = wsAnim["Zero"];
                    z.normalizedTime = 0.5f;
                    z.normalizedSpeed = 2f;
                    Conf.Line("zero len=" + Conf.F(z.length) + " t=" + Conf.F(z.time) +
                              " nt=" + Conf.F(z.normalizedTime) + " sp=" + Conf.F(z.speed) +
                              " nsp=" + Conf.F(z.normalizedSpeed));
                    break;
            }
        }

        void StepWrapSpeed()
        {
            if (Frame == 0)
            {
                wsRefObj = new GameObject("EvRef");
                wsRefObj.transform.SetParent(transform, false);
                wsAnim = gameObject.AddComponent<Animation>();
                wsAnim.playAutomatically = false;
                var clip = MakePosXClip("W", 0f, 4f, 0.5f, WrapMode.Default);
                clip.AddEvent(new AnimationEvent { time = 0f, functionName = "WsEv", stringParameter = "start", floatParameter = 1.5f, intParameter = 10, objectReferenceParameter = wsRefObj });
                clip.AddEvent(new AnimationEvent { time = 0.25f, functionName = "WsEv", stringParameter = "mid", floatParameter = 2.5f, intParameter = 20 });
                clip.AddEvent(new AnimationEvent { time = 0.5f, functionName = "WsEv", stringParameter = "end", floatParameter = 3.5f, intParameter = 30 });
                wsAnim.AddClip(clip, "W");

                var zero = new AnimationClip { name = "Zero", legacy = true, wrapMode = WrapMode.Once };
                wsAnim.AddClip(zero, "Zero");

                StartWsPhase(0);
                return;
            }

            wsPhaseFrame++;
            int phaseLen = (wsPhase == 2 || wsPhase == 10) ? 3 : 7;
            if (wsPhaseFrame >= phaseLen)
            {
                if (wsPhase < 10) StartWsPhase(wsPhase + 1);
                else Finish();
            }
        }

        // ---- Case: blending ----
        Animation blAnim;
        Transform blChild, blGrand;
        int blPhase;
        int blPhaseFrame;
        AnimationState blQueued1, blQueued2;

        void BlQueuedEv(AnimationEvent e)
        {
            Conf.Line("blqev p=" + blPhase + " f=" + blPhaseFrame +
                      " st=" + (e.animationState != null ? e.animationState.name : "null"));
        }

        void StartBlPhase(int phase)
        {
            blPhase = phase;
            blPhaseFrame = 0;
            blAnim.Stop();
            transform.localPosition = new Vector3(2f, 3f, 0f);
            blChild.localPosition = new Vector3(2f, 3f, 0f);
            blGrand.localPosition = new Vector3(2f, 3f, 0f);

            foreach (AnimationState s in blAnim)
            {
                s.layer = 0;
                s.blendMode = AnimationBlendMode.Blend;
                s.weight = 1f;
                s.speed = 1f;
                s.wrapMode = s.clip != null ? s.clip.wrapMode : WrapMode.Once;
            }
            if (phase == 8 || phase == 9)
                blAnim["Mix"].RemoveMixingTransform(blChild);

            switch (phase)
            {
                case 0: // Single Blend state at weight = 0.5 (does it normalize or blend with scene?)
                    blAnim["A"].enabled = true;
                    blAnim["A"].weight = 0.5f;
                    break;
                case 1: // Two Blend states on same layer: (0.25, 0.75)
                    blAnim["A"].enabled = true; blAnim["A"].weight = 0.25f;
                    blAnim["B"].enabled = true; blAnim["B"].weight = 0.75f;
                    break;
                case 2: // Two Blend states on same layer: (0.2, 0.2) sum < 1
                    blAnim["A"].enabled = true; blAnim["A"].weight = 0.2f;
                    blAnim["B"].enabled = true; blAnim["B"].weight = 0.2f;
                    break;
                case 3: // Two Blend states on same layer: (0.8, 0.8) sum > 1
                    blAnim["A"].enabled = true; blAnim["A"].weight = 0.8f;
                    blAnim["B"].enabled = true; blAnim["B"].weight = 0.8f;
                    break;
                case 4: // Layer 1 overrides Layer 0 (weight 1.0), partial curve (Y still from Layer 0)
                    blAnim["BaseXY"].layer = 0; blAnim["BaseXY"].enabled = true; blAnim["BaseXY"].weight = 1f;
                    blAnim["B"].layer = 1; blAnim["B"].enabled = true; blAnim["B"].weight = 1f;
                    break;
                case 5: // Layer 1 partially overrides Layer 0 (weight 0.5)
                    blAnim["BaseXY"].layer = 0; blAnim["BaseXY"].enabled = true; blAnim["BaseXY"].weight = 1f;
                    blAnim["B"].layer = 1; blAnim["B"].enabled = true; blAnim["B"].weight = 0.5f;
                    break;
                case 6: // Additive on top of Blend + two Additives
                    blAnim["BaseXY"].layer = 0; blAnim["BaseXY"].enabled = true; blAnim["BaseXY"].weight = 1f;
                    blAnim["Add1"].layer = 1; blAnim["Add1"].blendMode = AnimationBlendMode.Additive; blAnim["Add1"].enabled = true; blAnim["Add1"].weight = 0.5f;
                    blAnim["Add2"].layer = 1; blAnim["Add2"].blendMode = AnimationBlendMode.Additive; blAnim["Add2"].enabled = true; blAnim["Add2"].weight = 0.5f;
                    break;
                case 7: // Mixing transform (recursive = true)
                    blAnim["Mix"].AddMixingTransform(blChild, true);
                    blAnim["Mix"].enabled = true; blAnim["Mix"].weight = 1f;
                    break;
                case 8: // Mixing transform (recursive = false)
                    blAnim["Mix"].AddMixingTransform(blChild, false);
                    blAnim["Mix"].enabled = true; blAnim["Mix"].weight = 1f;
                    break;
                case 9: // CrossFade StopSameLayer (fadeLength = 0.25) while layer 1 plays
                    blAnim["A"].layer = 0;
                    blAnim["B"].layer = 0;
                    blAnim["BaseXY"].layer = 1;
                    blAnim.Play("A", PlayMode.StopSameLayer);
                    blAnim.Play("BaseXY", PlayMode.StopSameLayer);
                    blAnim.CrossFade("B", 0.25f, PlayMode.StopSameLayer);
                    break;
                case 10: // CrossFade fadeLength = 0 StopAll
                    blAnim["A"].layer = 0;
                    blAnim["BaseXY"].layer = 1;
                    blAnim.Play("A", PlayMode.StopSameLayer);
                    blAnim.Play("BaseXY", PlayMode.StopSameLayer);
                    blAnim.CrossFade("B", 0f, PlayMode.StopAll);
                    break;
                case 11: // Blend("B", 0.5, 0.25) then at phaseFrame 3 Blend("B", 0, 0.25)
                    blAnim.Play("A");
                    blAnim.Blend("B", 0.5f, 0.25f);
                    break;
                case 12: // PlayQueued CompleteOthers & PlayNow
                    blAnim["ShortA"].layer = 0;
                    blAnim["ShortB"].layer = 0;
                    blAnim.Play("ShortA");
                    blQueued1 = blAnim.PlayQueued("ShortB", QueueMode.CompleteOthers, PlayMode.StopSameLayer);
                    Conf.Line("pq1 name=" + (blQueued1 != null ? blQueued1.name : "null") +
                              " en=" + Conf.B(blQueued1 != null && blQueued1.enabled) +
                              " w=" + Conf.F(blQueued1 != null ? blQueued1.weight : -1f) +
                              " clips=" + blAnim.GetClipCount());
                    break;
                case 13: // CrossFadeQueued CompleteOthers
                    blAnim["ShortA"].layer = 0;
                    blAnim["ShortB"].layer = 0;
                    blAnim.Play("ShortA");
                    blQueued2 = blAnim.CrossFadeQueued("ShortB", 0.125f, QueueMode.CompleteOthers, PlayMode.StopSameLayer);
                    Conf.Line("cfq name=" + (blQueued2 != null ? blQueued2.name : "null") +
                              " en=" + Conf.B(blQueued2 != null && blQueued2.enabled) +
                              " clips=" + blAnim.GetClipCount());
                    break;
                case 14: // PlayQueued PlayNow
                    blAnim["ShortA"].layer = 0;
                    blAnim.Play("ShortA");
                    blQueued1 = blAnim.PlayQueued("ShortA", QueueMode.PlayNow, PlayMode.StopSameLayer);
                    Conf.Line("pqNow name=" + (blQueued1 != null ? blQueued1.name : "null") +
                              " en=" + Conf.B(blQueued1 != null && blQueued1.enabled) +
                              " shortAEn=" + Conf.B(blAnim["ShortA"].enabled));
                    break;
                case 15: // SyncLayer
                    blAnim["SyncShort"].layer = 2; blAnim["SyncShort"].enabled = true; blAnim["SyncShort"].weight = 0.5f;
                    blAnim["SyncLong"].layer = 2; blAnim["SyncLong"].enabled = true; blAnim["SyncLong"].weight = 0.5f;
                    blAnim.SyncLayer(2);
                    break;
                case 16: // CrossFadeQueued CompleteOthers into longer clip (0.5s)
                    blAnim["ShortA"].layer = 0;
                    blAnim["MedB"].layer = 0;
                    blAnim.Play("ShortA");
                    blQueued2 = blAnim.CrossFadeQueued("MedB", 0.125f, QueueMode.CompleteOthers, PlayMode.StopSameLayer);
                    break;
            }
        }

        void StepBlending()
        {
            if (Frame == 0)
            {
                blChild = new GameObject("Child").transform;
                blChild.SetParent(transform, false);
                blGrand = new GameObject("Grand").transform;
                blGrand.SetParent(blChild, false);

                blAnim = gameObject.AddComponent<Animation>();
                blAnim.playAutomatically = false;

                blAnim.AddClip(MakeConstPosClip("A", 10f, 0f, false, 1f, WrapMode.Loop), "A");
                blAnim.AddClip(MakeConstPosClip("B", 20f, 0f, false, 1f, WrapMode.Loop), "B");
                blAnim.AddClip(MakeConstPosClip("BaseXY", 10f, 30f, true, 1f, WrapMode.Loop), "BaseXY");
                blAnim.AddClip(MakePosXClip("Add1", 2f, 10f, 0.5f, WrapMode.Loop), "Add1");
                blAnim.AddClip(MakePosXClip("Add2", 1f, 5f, 0.5f, WrapMode.Loop), "Add2");
                blAnim.AddClip(MakePosXClip("ShortA", 0f, 4f, 0.25f, WrapMode.Once), "ShortA");
                var shortB = MakePosXClip("ShortB", 10f, 14f, 0.25f, WrapMode.Once);
                shortB.AddEvent(new AnimationEvent { time = 0.25f, functionName = "BlQueuedEv" });
                blAnim.AddClip(shortB, "ShortB");
                blAnim.AddClip(MakePosXClip("MedB", 10f, 18f, 0.5f, WrapMode.Once), "MedB");
                blAnim.AddClip(MakePosXClip("SyncShort", 0f, 4f, 0.5f, WrapMode.Loop), "SyncShort");
                blAnim.AddClip(MakePosXClip("SyncLong", 0f, 8f, 1.0f, WrapMode.Loop), "SyncLong");

                var mixClip = new AnimationClip { name = "Mix", legacy = true, frameRate = 8f, wrapMode = WrapMode.Loop };
                mixClip.SetCurve("", typeof(Transform), "localPosition.x", AnimationCurve.Constant(0f, 1f, 50f));
                mixClip.SetCurve("Child", typeof(Transform), "localPosition.x", AnimationCurve.Constant(0f, 1f, 60f));
                mixClip.SetCurve("Child/Grand", typeof(Transform), "localPosition.x", AnimationCurve.Constant(0f, 1f, 70f));
                blAnim.AddClip(mixClip, "Mix");

                StartBlPhase(0);
                return;
            }

            blPhaseFrame++;
            if (blPhase == 11 && blPhaseFrame == 3)
                blAnim.Blend("B", 0f, 0.25f);

            int phaseLen = 3;
            if (blPhase == 9) phaseLen = 5;
            else if (blPhase == 11) phaseLen = 7;
            else if (blPhase == 12 || blPhase == 13 || blPhase == 16) phaseLen = 8;
            else if (blPhase == 14 || blPhase == 15) phaseLen = 5;
            else if (blPhase == 6) phaseLen = 4;

            if (blPhaseFrame >= phaseLen)
            {
                if (blPhase < 16) StartBlPhase(blPhase + 1);
                else Finish();
            }
        }

        protected override void Step()
        {
            if (Conf.Case == "clips") { if (Frame == 0) RunClipsCase(); return; }
            if (Conf.Case == "playback") { StepPlayback(); return; }
            if (Conf.Case == "wrap-speed") { StepWrapSpeed(); return; }
            if (Conf.Case == "blending") { StepBlending(); return; }
            Finish();
        }

        void FixedUpdate()
        {
            if (Conf.Case == "playback" && pbPhys != null && Frame >= 0 && Frame <= 3)
            {
                Conf.Line("fixed f=" + Frame + " pt=" + Conf.F(pbPhys["P"].time) +
                          " px=" + Conf.P(pbPhys.transform.localPosition.x));
            }
        }

        void LateUpdate()
        {
            if (Frame < 0 || Conf.Done) return;

            if (Conf.Case == "playback" && pbAnim != null)
            {
                Conf.Line("late f=" + Frame +
                          " c1=" + Conf.B(pbAnim["C1"].enabled) + ":" + Conf.F(pbAnim["C1"].time) +
                          " c2=" + Conf.B(pbAnim["C2"].enabled) + ":" + Conf.F(pbAnim["C2"].time) +
                          " x=" + Conf.P(transform.localPosition.x) +
                          " auto=" + Conf.B(pbAuto.isPlaying) + ":" + Conf.F(pbAuto["Auto"].time) +
                          " physT=" + Conf.F(pbPhys["P"].time) + ":" + Conf.P(pbPhys.transform.localPosition.x));
            }
            else if (Conf.Case == "wrap-speed" && wsAnim != null)
            {
                AnimationState s = wsAnim["W"];
                Conf.Line("ws p=" + wsPhase + " f=" + wsPhaseFrame +
                          " en=" + Conf.B(s.enabled) +
                          " t=" + Conf.F(s.time) +
                          " nt=" + Conf.F(s.normalizedTime) +
                          " x=" + Conf.P(transform.localPosition.x));
            }
            else if (Conf.Case == "blending" && blAnim != null)
            {
                if (blPhase <= 6)
                {
                    Conf.Line("bl p=" + blPhase + " f=" + blPhaseFrame +
                              " x=" + Conf.P(transform.localPosition.x) +
                              " y=" + Conf.P(transform.localPosition.y));
                }
                else if (blPhase == 7 || blPhase == 8)
                {
                    Conf.Line("bl p=" + blPhase + " f=" + blPhaseFrame +
                              " rx=" + Conf.P(transform.localPosition.x) +
                              " cx=" + Conf.P(blChild.localPosition.x) +
                              " gx=" + Conf.P(blGrand.localPosition.x));
                }
                else if (blPhase == 9 || blPhase == 10 || blPhase == 11)
                {
                    Conf.Line("bl p=" + blPhase + " f=" + blPhaseFrame +
                              " a=" + Conf.B(blAnim["A"].enabled) + ":" + Conf.P(blAnim["A"].weight) +
                              " b=" + Conf.B(blAnim["B"].enabled) + ":" + Conf.P(blAnim["B"].weight) +
                              " xy=" + Conf.B(blAnim["BaseXY"].enabled) +
                              " x=" + Conf.P(transform.localPosition.x));
                }
                else if (blPhase == 12 || blPhase == 13 || blPhase == 16)
                {
                    AnimationState q = blPhase == 12 ? blQueued1 : blQueued2;
                    bool qAlive = q != null;
                    Conf.Line("bl p=" + blPhase + " f=" + blPhaseFrame +
                              " sa=" + Conf.B(blAnim["ShortA"].enabled) + ":" + Conf.P(blAnim["ShortA"].weight) +
                              " q=" + Conf.B(qAlive) + ":" + Conf.B(qAlive && q.enabled) + ":" +
                              (qAlive ? Conf.P(q.weight) : "0") + ":" + (qAlive ? Conf.F(q.time) : "0") +
                              " clips=" + blAnim.GetClipCount() +
                              " x=" + Conf.P(transform.localPosition.x));
                }
                else if (blPhase == 14)
                {
                    bool qAlive = blQueued1 != null;
                    Conf.Line("bl p=" + blPhase + " f=" + blPhaseFrame +
                              " sa=" + Conf.B(blAnim["ShortA"].enabled) + ":" + Conf.F(blAnim["ShortA"].time) +
                              " q=" + Conf.B(qAlive) + ":" + Conf.B(qAlive && blQueued1.enabled) + ":" +
                              (qAlive ? Conf.F(blQueued1.time) : "0"));
                }
                else if (blPhase == 15)
                {
                    Conf.Line("bl p=" + blPhase + " f=" + blPhaseFrame +
                              " sNt=" + Conf.P(blAnim["SyncShort"].normalizedTime) +
                              " lNt=" + Conf.P(blAnim["SyncLong"].normalizedTime) +
                              " sSp=" + Conf.P(blAnim["SyncShort"].speed) +
                              " lSp=" + Conf.P(blAnim["SyncLong"].speed));
                }
            }
        }
    }
}
