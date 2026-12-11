// Float semantics: Unity's Mono keeps float32 intermediates in double and narrows them only when they are stored,
// passed, returned or converted (radical#444, dn2cpp --float-semantics mono). The cases are those of
// tests/dn2cpp/FloatSemanticsFixture.cs, here measured in Unity's own player. The inputs are mutable statics so no
// compiler folds them.
using System;
using System.Runtime.CompilerServices;

namespace RadicalConformance
{
    [ConformanceProbe("float")]
    public class FloatProbe : Probe
    {
        struct Holder { public float x; }

        static float Start = 0.016f, Wait = 0.4f, TimeV = 0.416f;
        static float One = 1f, Ulp = 5.96046448e-08f;
        static float Hundredth = 0.01f, Hundred = 100f;
        static bool Flag = true;
        static float Field;
        static float[] Arr = new float[1];

        [MethodImpl(MethodImplOptions.NoInlining)]
        static bool Greater(float x, float y) { return x > y; }

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        static bool GreaterInlined(float x, float y) { return x > y; }

        [MethodImpl(MethodImplOptions.NoInlining)]
        static float Sum(float x, float y) { return x + y; }

        [MethodImpl(MethodImplOptions.NoInlining)]
        static void Add(ref float slot, float x, float y) { slot = slot + x + y; }

        static void Out(string key, string value) { Conf.Line(key + "=" + value); }

        protected override void Step()
        {
            // Comparisons see the unrounded sum unless something stored it.
            Out("cmp_expr", Conf.B(TimeV > Start + Wait));
            float local = Start + Wait;
            Out("cmp_local", Conf.B(TimeV > local));
            Field = Start + Wait;
            Out("cmp_field", Conf.B(TimeV > Field));
            Arr[0] = Start + Wait;
            Out("cmp_element", Conf.B(TimeV > Arr[0]));
            Out("cmp_arg", Conf.B(Greater(TimeV, Start + Wait)));
            Out("cmp_arg_inlined", Conf.B(GreaterInlined(TimeV, Start + Wait)));
            Out("cmp_return", Conf.B(TimeV > Sum(Start, Wait)));
            Out("cmp_conv_r4", Conf.B(TimeV > (float)(Start + Wait)));
            Out("cmp_join", Conf.B(TimeV > (Flag ? Start + Wait : Start)));
            // A loaded (narrowed) value still takes part in double arithmetic.
            Arr[0] = One + Ulp;
            Out("cmp_reloaded", Conf.B(Arr[0] + Ulp > One));
            // Chained operations round once, at the store.
            float chain = One + Ulp + Ulp;
            Out("chain_store", Conf.F(chain));
            Out("chain_cmp", Conf.B(One + Ulp + Ulp > One));
            Holder h;
            h.x = One;
            h.x = h.x + Ulp + Ulp;
            Out("compound_field", Conf.F(h.x));
            float slot = One;
            Add(ref slot, Ulp, Ulp);
            Out("compound_byref", Conf.F(slot));
            // Conversions of an intermediate: to int truncates the double, to double keeps it.
            Out("conv_i4", ((int)(Hundredth * Hundred)).ToString());
            Out("conv_r8", Conf.D((double)(Start + Wait)));
            // Arguments narrow, whether the call is real or an intrinsic.
            Out("arg_max", Conf.B(Math.Max(One + Ulp, One) > One));
            Out("arg_abs", Conf.B(Math.Abs(One + Ulp) > One));
            // An engine call narrows its argument too.
            Out("mathf_floor", ((int)UnityEngine.Mathf.Floor(Hundredth * Hundred)).ToString());
            Finish();
        }
    }
}
