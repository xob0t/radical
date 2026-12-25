using System.Text;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("math-curves-prefs")]
    public class MathCurvesPrefsProbe : Probe
    {
        static string C(Color c) { return Conf.F(c.r) + "," + Conf.F(c.g) + "," + Conf.F(c.b) + "," + Conf.F(c.a); }

        static string M(Matrix4x4 m)
        {
            var sb = new StringBuilder();
            for (int r = 0; r < 4; r++)
                for (int c = 0; c < 4; c++)
                {
                    if (sb.Length > 0) sb.Append(',');
                    sb.Append(Conf.F(m[r, c]));
                }
            return sb.ToString();
        }

        static string Kf(Keyframe k)
        {
            return Conf.F(k.time) + "," + Conf.F(k.value) + "," + Conf.F(k.inTangent) + "," + Conf.F(k.outTangent) +
                   "," + ((int)k.weightedMode) + "," + Conf.F(k.inWeight) + "," + Conf.F(k.outWeight);
        }

        protected override void Step()
        {
            TestPlayerPrefs();
            TestGradient();
            TestAnimationCurve();
            TestQuaternionBindings();
            TestMatrix4x4Bindings();
            Finish();
        }

        void TestPlayerPrefs()
        {
            const string P = "__rad_conf_prefs_";
            string[] keys = { P + "i", P + "i2", P + "f", P + "f2", P + "s", P + "s_empty", P + "s_spec", P + "cross", P + "miss" };
            foreach (string k in keys) PlayerPrefs.DeleteKey(k);

            Conf.Line("pp-pre has_i=" + Conf.B(PlayerPrefs.HasKey(P + "i")) +
                      " def_i=" + PlayerPrefs.GetInt(P + "miss", -77) +
                      " def_f=" + Conf.F(PlayerPrefs.GetFloat(P + "miss", 1.25f)) +
                      " def_s=" + PlayerPrefs.GetString(P + "miss", "fallback") +
                      " def_s0=" + PlayerPrefs.GetString(P + "miss"));

            PlayerPrefs.SetInt(P + "i", -42);
            PlayerPrefs.SetInt(P + "i2", int.MaxValue);
            PlayerPrefs.SetFloat(P + "f", 3.1415927f);
            PlayerPrefs.SetFloat(P + "f2", -0.000125f);
            PlayerPrefs.SetString(P + "s", "hello");
            PlayerPrefs.SetString(P + "s_empty", "");
            PlayerPrefs.SetString(P + "s_spec", "a b%20\nc");
            PlayerPrefs.Save();

            Conf.Begin("pp-basic");
            Conf.Add("has_i", Conf.B(PlayerPrefs.HasKey(P + "i")));
            Conf.Add("i", PlayerPrefs.GetInt(P + "i", 0));
            Conf.Add("i2", PlayerPrefs.GetInt(P + "i2", 0));
            Conf.Add("f", Conf.F(PlayerPrefs.GetFloat(P + "f", 0f)));
            Conf.Add("f2", Conf.F(PlayerPrefs.GetFloat(P + "f2", 0f)));
            Conf.Add("s", PlayerPrefs.GetString(P + "s", "def"));
            Conf.Add("s_empty", "'" + PlayerPrefs.GetString(P + "s_empty", "def") + "'");
            Conf.Add("s_spec_ok", Conf.B(PlayerPrefs.GetString(P + "s_spec", "") == "a b%20\nc"));
            Conf.End();

            // Cross-type reads
            Conf.Begin("pp-cross");
            Conf.Add("i_as_f", Conf.F(PlayerPrefs.GetFloat(P + "i", -9.5f)));
            Conf.Add("i_as_s", PlayerPrefs.GetString(P + "i", "defI"));
            Conf.Add("f_as_i", PlayerPrefs.GetInt(P + "f", -88));
            Conf.Add("f_as_s", PlayerPrefs.GetString(P + "f", "defF"));
            Conf.Add("s_as_i", PlayerPrefs.GetInt(P + "s", -99));
            Conf.Add("s_as_f", Conf.F(PlayerPrefs.GetFloat(P + "s", -7.5f)));
            Conf.End();

            // Overwrite with different type
            PlayerPrefs.SetInt(P + "cross", 123);
            PlayerPrefs.SetString(P + "cross", "now_str");
            Conf.Line("pp-overwrite i=" + PlayerPrefs.GetInt(P + "cross", -1) +
                      " s=" + PlayerPrefs.GetString(P + "cross", "def") +
                      " has=" + Conf.B(PlayerPrefs.HasKey(P + "cross")));

            // DeleteKey
            PlayerPrefs.DeleteKey(P + "i");
            PlayerPrefs.DeleteKey(P + "miss");
            Conf.Line("pp-del has_i=" + Conf.B(PlayerPrefs.HasKey(P + "i")) +
                      " get_i=" + PlayerPrefs.GetInt(P + "i", 555));

            // DeleteAll
            PlayerPrefs.DeleteAll();
            Conf.Line("pp-delall has_f=" + Conf.B(PlayerPrefs.HasKey(P + "f")) +
                      " has_s=" + Conf.B(PlayerPrefs.HasKey(P + "s")) +
                      " has_cross=" + Conf.B(PlayerPrefs.HasKey(P + "cross")));
            PlayerPrefs.Save();
        }

        void TestGradient()
        {
            var gDef = new Gradient();
            Conf.Line("grad-def mode=" + ((int)gDef.mode) + " cs=" + ((int)gDef.colorSpace) +
                      " nc=" + gDef.colorKeys.Length + " na=" + gDef.alphaKeys.Length +
                      " e0=" + C(gDef.Evaluate(0f)) + " e5=" + C(gDef.Evaluate(0.5f)) + " e1=" + C(gDef.Evaluate(1f)));

            // Unsorted keys + independent alpha times + out-of-range key times + alpha on color key
            var gBlend = new Gradient();
            gBlend.SetKeys(
                new[] {
                    new GradientColorKey(new Color(0f, 0f, 1f, 0.2f), 1.2f),
                    new GradientColorKey(new Color(1f, 0f, 0f, 0.3f), -0.1f),
                    new GradientColorKey(new Color(0f, 1f, 0f, 0.4f), 0.4f)
                },
                new[] {
                    new GradientAlphaKey(0.8f, 0.75f),
                    new GradientAlphaKey(0.2f, 0.25f)
                }
            );
            var ck = gBlend.colorKeys;
            var ak = gBlend.alphaKeys;
            Conf.Line("grad-sorted nc=" + ck.Length + " c0=" + C(ck[0].color) + "@" + Conf.F(ck[0].time) +
                      " c1=" + C(ck[1].color) + "@" + Conf.F(ck[1].time) +
                      " c2=" + C(ck[2].color) + "@" + Conf.F(ck[2].time) +
                      " na=" + ak.Length + " a0=" + Conf.F(ak[0].alpha) + "@" + Conf.F(ak[0].time) +
                      " a1=" + Conf.F(ak[1].alpha) + "@" + Conf.F(ak[1].time));

            float[] samples = { -0.5f, 0f, 0.2f, 0.25f, 0.4f, 0.5f, 0.75f, 1f, 1.5f };
            foreach (float t in samples)
                Conf.Line("grad-blend t=" + Conf.F(t) + " c=" + C(gBlend.Evaluate(t)));

            // GradientMode.Fixed
            var gFixed = new Gradient();
            gFixed.mode = GradientMode.Fixed;
            gFixed.SetKeys(
                new[] {
                    new GradientColorKey(new Color(1f, 0f, 0f, 1f), 0.25f),
                    new GradientColorKey(new Color(0f, 1f, 0f, 1f), 0.5f),
                    new GradientColorKey(new Color(0f, 0f, 1f, 1f), 0.75f)
                },
                new[] {
                    new GradientAlphaKey(0.1f, 0.3f),
                    new GradientAlphaKey(0.9f, 0.7f)
                }
            );
            float[] fSamples = { 0f, 0.24f, 0.25f, 0.26f, 0.5f, 0.75f, 0.8f, 1f };
            foreach (float t in fSamples)
                Conf.Line("grad-fixed t=" + Conf.F(t) + " c=" + C(gFixed.Evaluate(t)));

            // GradientMode.PerceptualBlend
            var gPerc = new Gradient();
            gPerc.mode = GradientMode.PerceptualBlend;
            gPerc.SetKeys(
                new[] {
                    new GradientColorKey(new Color(1f, 0f, 0f, 1f), 0f),
                    new GradientColorKey(new Color(0f, 0f, 1f, 1f), 0.5f),
                    new GradientColorKey(new Color(0f, 1f, 0f, 1f), 1f)
                },
                new[] {
                    new GradientAlphaKey(0.2f, 0f),
                    new GradientAlphaKey(0.8f, 1f)
                }
            );
            foreach (float t in new[] { 0f, 0.25f, 0.5f, 0.75f, 1f })
                Conf.Line("grad-perc t=" + Conf.F(t) + " c=" + C(gPerc.Evaluate(t)));

            // Empty, 1-key, and 8-key gradients
            var gEmpty = new Gradient();
            gEmpty.SetKeys(new GradientColorKey[0], new GradientAlphaKey[0]);
            Conf.Line("grad-empty nc=" + gEmpty.colorKeys.Length + " na=" + gEmpty.alphaKeys.Length +
                      " e=" + C(gEmpty.Evaluate(0.5f)));

            var gOne = new Gradient();
            gOne.SetKeys(
                new[] { new GradientColorKey(new Color(0.25f, 0.5f, 0.75f, 1f), 0.5f) },
                new[] { new GradientAlphaKey(0.4f, 0.3f) }
            );
            Conf.Line("grad-one nc=" + gOne.colorKeys.Length + " na=" + gOne.alphaKeys.Length +
                      " e0=" + C(gOne.Evaluate(0f)) + " e5=" + C(gOne.Evaluate(0.5f)) + " e1=" + C(gOne.Evaluate(1f)));

            var ck8 = new GradientColorKey[8];
            var ak8 = new GradientAlphaKey[8];
            for (int i = 0; i < 8; i++)
            {
                float u = i / 7f;
                ck8[i] = new GradientColorKey(new Color(u, 1f - u, 0.5f * u, 1f), u);
                ak8[i] = new GradientAlphaKey(0.1f + 0.8f * u, u);
            }
            var g8 = new Gradient();
            g8.SetKeys(ck8, ak8);
            Conf.Line("grad-8 nc=" + g8.colorKeys.Length + " na=" + g8.alphaKeys.Length +
                      " e=" + C(g8.Evaluate(0.37f)));

            // Equals
            var gEq = new Gradient();
            gEq.SetKeys(gBlend.colorKeys, gBlend.alphaKeys);
            Conf.Line("grad-eq same=" + Conf.B(gBlend.Equals(gEq)) + " diff=" + Conf.B(gBlend.Equals(gFixed)));
            gEq.mode = GradientMode.Fixed;
            Conf.Line("grad-eq-mode=" + Conf.B(gBlend.Equals(gEq)));
        }

        void TestAnimationCurve()
        {
            // Empty and 1-key curves
            var cEmpty = new AnimationCurve();
            Conf.Line("ac-empty len=" + cEmpty.length + " pre=" + ((int)cEmpty.preWrapMode) +
                      " post=" + ((int)cEmpty.postWrapMode) + " e=" + Conf.F(cEmpty.Evaluate(0.5f)));

            var cOne = new AnimationCurve(new Keyframe(2f, 7.5f));
            Conf.Line("ac-one len=" + cOne.length + " e0=" + Conf.F(cOne.Evaluate(0f)) +
                      " e2=" + Conf.F(cOne.Evaluate(2f)) + " e5=" + Conf.F(cOne.Evaluate(5f)));

            // Wrap modes with non-zero start time [1, 3]
            var cWrap = new AnimationCurve(
                new Keyframe(1f, 2f, 0f, 3f),
                new Keyframe(3f, 8f, 3f, 0f)
            );
            WrapMode[] modes = { WrapMode.ClampForever, WrapMode.Once, WrapMode.Loop, WrapMode.PingPong, WrapMode.Default };
            float[] wTimes = { -2.5f, -1f, 0f, 0.5f, 1f, 2f, 3f, 3.5f, 5f, 5.5f, 7f };
            foreach (WrapMode m in modes)
            {
                cWrap.preWrapMode = m;
                cWrap.postWrapMode = m;
                var sb = new StringBuilder();
                foreach (float wt in wTimes)
                {
                    if (sb.Length > 0) sb.Append(',');
                    sb.Append(Conf.F(cWrap.Evaluate(wt)));
                }
                Conf.Line("ac-wrap m=" + ((int)m) + " vals=" + sb.ToString());
            }

            // Step tangents (+Inf / -Inf)
            var cStep = new AnimationCurve(
                new Keyframe(0f, 1f, 0f, float.PositiveInfinity),
                new Keyframe(1f, 5f, 0f, float.NegativeInfinity),
                new Keyframe(2f, 9f, float.PositiveInfinity, 0f),
                new Keyframe(3f, 12f, 0f, 0f)
            );
            foreach (float st in new[] { 0f, 0.5f, 0.999f, 1f, 1.5f, 2f, 2.5f, 3f })
                Conf.Line("ac-step t=" + Conf.F(st) + " v=" + Conf.F(cStep.Evaluate(st)));

            // Weighted keyframes
            var k0 = new Keyframe(0f, 0f, 0f, 2f, 0f, 0.1f);
            k0.weightedMode = WeightedMode.Out;
            var k1 = new Keyframe(2f, 4f, -1f, 1f, 0.8f, 0.9f);
            k1.weightedMode = WeightedMode.Both;
            var k2 = new Keyframe(4f, 1f, 3f, 0f, 0.2f, 0f);
            k2.weightedMode = WeightedMode.In;
            var cWeight = new AnimationCurve(k0, k1, k2);
            foreach (float wt in new[] { 0f, 0.25f, 0.5f, 1f, 1.5f, 2f, 2.5f, 3f, 3.5f, 4f })
                Conf.Line("ac-weight t=" + Conf.F(wt) + " v=" + Conf.F(cWeight.Evaluate(wt)));

            // AddKey(t, v), duplicate, MoveKey, RemoveKey
            var cEdit = new AnimationCurve();
            int i0 = cEdit.AddKey(0f, 0f);
            int i1 = cEdit.AddKey(2f, 4f);
            int i2 = cEdit.AddKey(1f, 3f);
            int iDup = cEdit.AddKey(1f, 99f);
            Conf.Line("ac-add idx=" + i0 + "," + i1 + "," + i2 + "," + iDup + " len=" + cEdit.length);
            for (int i = 0; i < cEdit.length; i++)
                Conf.Line("ac-add-k" + i + " " + Kf(cEdit[i]));

            int m1 = cEdit.MoveKey(2, new Keyframe(0.5f, 1.5f, 1f, 2f));
            int mCol = cEdit.MoveKey(1, new Keyframe(1f, 9f, 0f, 0f)); // collides with index 2 at t=1
            Conf.Line("ac-move m1=" + m1 + " mCol=" + mCol + " len=" + cEdit.length);
            for (int i = 0; i < cEdit.length; i++)
                Conf.Line("ac-move-k" + i + " " + Kf(cEdit[i]));

            cEdit.RemoveKey(0);
            var remSb = new StringBuilder();
            for (int i = 0; i < cEdit.length; i++)
            {
                if (i > 0) remSb.Append(',');
                remSb.Append(Conf.F(cEdit[i].time));
            }
            Conf.Line("ac-remove len=" + cEdit.length + " times=" + remSb.ToString());

            // SmoothTangents
            var cSmooth = new AnimationCurve(
                new Keyframe(0f, 0f, 5f, -5f),
                new Keyframe(1f, 3f, 5f, -5f),
                new Keyframe(3f, 1f, 5f, -5f),
                new Keyframe(4f, 5f, 5f, -5f)
            );
            cSmooth.SmoothTangents(0, 0f);
            cSmooth.SmoothTangents(1, 0f);
            cSmooth.SmoothTangents(2, 0.5f);
            cSmooth.SmoothTangents(3, 1f);
            for (int i = 0; i < cSmooth.length; i++)
                Conf.Line("ac-smooth-k" + i + " " + Kf(cSmooth[i]));

            var cSmoothNeg = new AnimationCurve(
                new Keyframe(0f, 0f),
                new Keyframe(1f, 2f),
                new Keyframe(3f, 0f)
            );
            cSmoothNeg.SmoothTangents(1, -1f);
            Conf.Line("ac-smooth-neg " + Kf(cSmoothNeg[1]));

            // CopyFrom / ClearKeys / Equals
            var cCopy = new AnimationCurve();
            cCopy.CopyFrom(cSmooth);
            Conf.Line("ac-copy eq=" + Conf.B(cCopy.Equals(cSmooth)) + " len=" + cCopy.length);
            cCopy.ClearKeys();
            Conf.Line("ac-clear len=" + cCopy.length + " eq=" + Conf.B(cCopy.Equals(cSmooth)));
        }

        void TestQuaternionBindings()
        {
            // LookRotation: valid, orthogonal, collinear
            Conf.Line("q-look-valid " + Conf.Q(Quaternion.LookRotation(new Vector3(1f, 2f, 3f), Vector3.up)));
            Conf.Line("q-look-ortho " + Conf.Q(Quaternion.LookRotation(Vector3.right, Vector3.up)));
            Conf.Line("q-look-col-pos " + Conf.Q(Quaternion.LookRotation(Vector3.up, Vector3.up)));
            Conf.Line("q-look-col-neg " + Conf.Q(Quaternion.LookRotation(Vector3.down, Vector3.up)));

            // FromToRotation: same, orthogonal, antiparallel, zero
            Conf.Line("q-ft-same " + Conf.Q(Quaternion.FromToRotation(Vector3.right, Vector3.right)));
            Conf.Line("q-ft-ortho " + Conf.Q(Quaternion.FromToRotation(Vector3.right, Vector3.up)));
            Conf.Line("q-ft-anti-x " + Conf.Q(Quaternion.FromToRotation(Vector3.right, Vector3.left)));
            Conf.Line("q-ft-anti-y " + Conf.Q(Quaternion.FromToRotation(Vector3.up, Vector3.down)));
            Conf.Line("q-ft-anti-z " + Conf.Q(Quaternion.FromToRotation(Vector3.forward, Vector3.back)));
            Conf.Line("q-ft-anti-d " + Conf.Q(Quaternion.FromToRotation(new Vector3(1f, 2f, 3f), new Vector3(-1f, -2f, -3f))));
            Conf.Line("q-ft-zero " + Conf.Q(Quaternion.FromToRotation(Vector3.zero, Vector3.up)));

            // Slerp / SlerpUnclamped / Lerp / LerpUnclamped / RotateTowards
            Quaternion qa = Quaternion.Euler(10f, 20f, 30f);
            Quaternion qb = Quaternion.Euler(120f, -45f, 80f);
            Quaternion qbNeg = new Quaternion(-qb.x, -qb.y, -qb.z, -qb.w);
            foreach (float t in new[] { -0.5f, 0f, 0.25f, 0.5f, 1f, 1.5f })
            {
                Conf.Line("q-slerp t=" + Conf.F(t) + " c=" + Conf.Q(Quaternion.Slerp(qa, qb, t)) +
                          " u=" + Conf.Q(Quaternion.SlerpUnclamped(qa, qb, t)));
                Conf.Line("q-lerp t=" + Conf.F(t) + " c=" + Conf.Q(Quaternion.Lerp(qa, qb, t)) +
                          " u=" + Conf.Q(Quaternion.LerpUnclamped(qa, qb, t)));
            }
            Conf.Line("q-slerp-neg " + Conf.Q(Quaternion.Slerp(qa, qbNeg, 0.35f)));
            Conf.Line("q-lerp-neg " + Conf.Q(Quaternion.Lerp(qa, qbNeg, 0.35f)));
            Conf.Line("q-rot-tow-part " + Conf.Q(Quaternion.RotateTowards(qa, qb, 15f)));
            Conf.Line("q-rot-tow-full " + Conf.Q(Quaternion.RotateTowards(qa, qb, 360f)));

            // Euler / eulerAngles / ToAngleAxis / Inverse
            Vector3[] eulers = {
                new Vector3(0f, 0f, 0f),
                new Vector3(30f, 45f, 60f),
                new Vector3(-30f, 200f, -90f),
                new Vector3(90f, 35f, 0f),
                new Vector3(-90f, 45f, 0f)
            };
            for (int i = 0; i < eulers.Length; i++)
            {
                Quaternion qe = Quaternion.Euler(eulers[i]);
                qe.ToAngleAxis(out float ang, out Vector3 ax);
                Conf.Line("q-euler-" + i + " q=" + Conf.Q(qe) + " ea=" + Conf.V(qe.eulerAngles) +
                          " ang=" + Conf.F(ang) + " ax=" + Conf.V(ax) + " inv=" + Conf.Q(Quaternion.Inverse(qe)));
            }
        }

        void TestMatrix4x4Bindings()
        {
            Vector3 pos = new Vector3(1f, -2f, 3f);
            Quaternion rot = Quaternion.Euler(20f, 40f, -30f);

            // TRS & SetTRS & ValidTRS & lossyScale & rotation across positive/negative/zero scales
            Vector3[] scales = {
                new Vector3(1f, 1f, 1f),
                new Vector3(2f, 3f, 4f),
                new Vector3(-2f, 3f, 4f),
                new Vector3(2f, -3f, 4f),
                new Vector3(2f, 3f, -4f),
                new Vector3(-2f, -3f, 4f),
                new Vector3(-2f, -3f, -4f)
            };
            for (int i = 0; i < scales.Length; i++)
            {
                Matrix4x4 trs = Matrix4x4.TRS(pos, rot, scales[i]);
                Matrix4x4 setTrs = Matrix4x4.zero;
                setTrs.SetTRS(pos, rot, scales[i]);
                Conf.Begin("m-trs-" + i);
                Conf.Add("eq", Conf.B(trs == setTrs));
                Conf.Add("valid", Conf.B(trs.ValidTRS()));
                Conf.Add("det", Conf.F(trs.determinant));
                Conf.Add("ls", Conf.V(trs.lossyScale));
                Conf.Add("rot", Conf.Q(trs.rotation));
                Conf.End();
            }

            // ValidTRS edge cases
            Matrix4x4 shear = Matrix4x4.identity;
            shear[0, 1] = 0.5f;
            Matrix4x4 badRow = Matrix4x4.identity;
            badRow[3, 3] = 2f;
            Matrix4x4 persp = Matrix4x4.Perspective(60f, 1.5f, 0.1f, 100f);
            Matrix4x4 zeroScale = Matrix4x4.TRS(pos, rot, new Vector3(2f, 0f, 3f));
            Conf.Begin("m-valid");
            Conf.Add("id", Conf.B(Matrix4x4.identity.ValidTRS()));
            Conf.Add("zero", Conf.B(Matrix4x4.zero.ValidTRS()));
            Conf.Add("zscale", Conf.B(zeroScale.ValidTRS()));
            Conf.Add("shear", Conf.B(shear.ValidTRS()));
            Conf.Add("badrow", Conf.B(badRow.ValidTRS()));
            Conf.Add("persp", Conf.B(persp.ValidTRS()));
            Conf.Add("is_id_t", Conf.B(Matrix4x4.identity.isIdentity));
            Conf.Add("is_id_f", Conf.B(shear.isIdentity));
            Conf.End();

            // inverse & Inverse3DAffine
            Matrix4x4 aff = Matrix4x4.TRS(pos, rot, new Vector3(2f, 3f, 4f));
            Conf.Line("m-inv-aff " + M(aff.inverse));
            Conf.Line("m-inv-persp " + M(persp.inverse));
            Conf.Line("m-inv-zero " + M(Matrix4x4.zero.inverse));

            Matrix4x4 inv3d = Matrix4x4.identity;
            bool okAff = Matrix4x4.Inverse3DAffine(aff, ref inv3d);
            Conf.Line("m-inv3d-aff ok=" + Conf.B(okAff) + " m=" + M(inv3d));
            Matrix4x4 inv3dZero = Matrix4x4.identity;
            bool okZero = Matrix4x4.Inverse3DAffine(Matrix4x4.zero, ref inv3dZero);
            Conf.Line("m-inv3d-zero ok=" + Conf.B(okZero) + " m=" + M(inv3dZero));
            Matrix4x4 inv3dNonAff = Matrix4x4.identity;
            bool okNonAff = Matrix4x4.Inverse3DAffine(persp, ref inv3dNonAff);
            Conf.Line("m-inv3d-nonaff ok=" + Conf.B(okNonAff) + " m=" + M(inv3dNonAff));

            // Ortho / Perspective / Frustum / LookAt / transpose
            Matrix4x4 ortho = Matrix4x4.Ortho(-10f, 10f, -5f, 5f, 0.1f, 100f);
            Matrix4x4 frust = Matrix4x4.Frustum(-1f, 2f, -0.5f, 1.5f, 0.5f, 50f);
            Matrix4x4 look = Matrix4x4.LookAt(new Vector3(1f, 2f, 3f), new Vector3(4f, 5f, 6f), Vector3.up);
            Conf.Line("m-ortho " + M(ortho));
            Conf.Line("m-persp " + M(persp));
            Conf.Line("m-frustum " + M(frust));
            Conf.Line("m-lookat " + M(look));
            Conf.Line("m-transp " + M(aff.transpose));
        }
    }
}
