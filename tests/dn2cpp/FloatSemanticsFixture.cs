// Float32 expressions whose results differ between float32 evaluation (IL2CPP, dn2cpp's default) and Unity's Mono,
// which keeps float32 intermediates in double and narrows them only when they are stored or converted.
// tests/dn2cpp/float_semantics_test.py transpiles this file with and without --float-semantics mono and checks every
// "name=value" line Run() returns. The inputs are mutable statics so no compiler folds them.
// Plain C# 5: the .NET Framework's csc builds it.
using System;
using System.Runtime.CompilerServices;
using System.Text;

namespace FloatFixture
{
    public struct Holder
    {
        public float x;
    }

    public static class Probe
    {
        // start + 0.4f: the float32 sum rounds up onto Time, the exact (double) sum is below it.
        public static float Start = 0.016f, Wait = 0.4f, Time = 0.416f;
        // One, Ulp = 2^-24: One + Ulp rounds to One in float32 (a tie to even), is exact in double.
        public static float One = 1f, Ulp = 5.96046448e-08f;
        // 0.01f * 100f is 0.99999998 in double, 1.0 in float32.
        public static float Hundredth = 0.01f, Hundred = 100f;
        public static bool Flag = true;
        public static float Field;
        public static float[] Array = new float[1];
        public static float Big = 3e9f, Negative = -1f, NaN = float.NaN;
        public static double D1 = 1e6, D2 = 1.1, D3 = 50.3, D4 = 10.5, D5 = 0.3, D6 = 0.7, D7 = 12345.678;
        public static float F1 = 1000f, F2 = 0.5f;

        [MethodImpl(MethodImplOptions.NoInlining)]
        static bool Greater(float x, float y) { return x > y; }

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        static bool GreaterInlined(float x, float y) { return x > y; }

        [MethodImpl(MethodImplOptions.NoInlining)]
        static float Sum(float x, float y) { return x + y; }

        [MethodImpl(MethodImplOptions.NoInlining)]
        static void Add(ref float slot, float x, float y) { slot = slot + x + y; }

        static string Bits(float f) { return BitConverter.ToInt32(BitConverter.GetBytes(f), 0).ToString("X8"); }
        static string Bits(double d) { return BitConverter.DoubleToInt64Bits(d).ToString("X16"); }
        static int B(bool b) { return b ? 1 : 0; }

        public static string Run()
        {
            var sb = new StringBuilder();
            // Comparisons see the unrounded sum unless something stored it.
            sb.Append("cmp_expr=").Append(B(Time > Start + Wait)).Append('\n');
            float local = Start + Wait;
            sb.Append("cmp_local=").Append(B(Time > local)).Append('\n');
            Field = Start + Wait;
            sb.Append("cmp_field=").Append(B(Time > Field)).Append('\n');
            Array[0] = Start + Wait;
            sb.Append("cmp_element=").Append(B(Time > Array[0])).Append('\n');
            sb.Append("cmp_arg=").Append(B(Greater(Time, Start + Wait))).Append('\n');
            sb.Append("cmp_arg_inlined=").Append(B(GreaterInlined(Time, Start + Wait))).Append('\n');
            sb.Append("cmp_return=").Append(B(Time > Sum(Start, Wait))).Append('\n');
            sb.Append("cmp_conv_r4=").Append(B(Time > (float)(Start + Wait))).Append('\n');
            sb.Append("cmp_join=").Append(B(Time > (Flag ? Start + Wait : Start))).Append('\n');
            // A loaded (narrowed) value still takes part in double arithmetic.
            Array[0] = One + Ulp;
            sb.Append("cmp_reloaded=").Append(B(Array[0] + Ulp > One)).Append('\n');
            // Chained operations round once, at the store.
            float chain = One + Ulp + Ulp;
            sb.Append("chain_store=").Append(Bits(chain)).Append('\n');
            sb.Append("chain_cmp=").Append(B(One + Ulp + Ulp > One)).Append('\n');
            Holder h;
            h.x = One;
            h.x = h.x + Ulp + Ulp;
            sb.Append("compound_field=").Append(Bits(h.x)).Append('\n');
            float slot = One;
            Add(ref slot, Ulp, Ulp);
            sb.Append("compound_byref=").Append(Bits(slot)).Append('\n');
            // Conversions of an intermediate: to int truncates the double, to double keeps it.
            sb.Append("conv_i4=").Append((int)(Hundredth * Hundred)).Append('\n');
            sb.Append("conv_r8=").Append(Bits((double)(Start + Wait))).Append('\n');
            // Arguments narrow, whether the call is real or an intrinsic.
            sb.Append("arg_max=").Append(B(Math.Max(One + Ulp, One) > One)).Append('\n');
            sb.Append("arg_abs=").Append(B(Math.Abs(One + Ulp) > One)).Append('\n');
            // Mono drops a box immediately unboxed, so the value keeps its double.
            sb.Append("info_box_unbox=").Append(B((float)(object)(One + Ulp) > One)).Append('\n');
            // Out-of-range float -> int, and the double math functions: reported, not checked.
            sb.Append("info_conv_i4_big=").Append((int)Big).Append('\n');
            sb.Append("info_conv_i4_nan=").Append((int)NaN).Append('\n');
            sb.Append("info_conv_u4_negative=").Append((uint)Negative).Append('\n');
            sb.Append("info_conv_i8_big=").Append((long)(Big * Big * Big)).Append('\n');
            sb.Append("info_sin=").Append(Bits(Math.Sin(D1))).Append('\n');
            sb.Append("info_pow=").Append(Bits(Math.Pow(D2, D3))).Append('\n');
            sb.Append("info_exp=").Append(Bits(Math.Exp(D4))).Append('\n');
            sb.Append("info_atan2=").Append(Bits(Math.Atan2(D5, D6))).Append('\n');
            sb.Append("info_log=").Append(Bits(Math.Log(D7))).Append('\n');
            sb.Append("info_sinf=").Append(Bits((float)Math.Sin(F1))).Append('\n');
            sb.Append("info_sqrtf=").Append(Bits((float)Math.Sqrt(F2))).Append('\n');
            return sb.ToString();
        }
    }
}
