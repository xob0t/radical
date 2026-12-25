// Fixture for tests/dn2cpp/mathf_intrinsics_test.py: exercises all 20 bit-exact UnityEngine.Mathf
// intrinsics in RadicalCallIntrinsics.cs (direct calls, nested calls, side-effect order, delegate
// bindings, special IEEE-754 values, and --float-semantics mono vs ieee32 parity), while verifying
// that transcendentals (Sin/Cos), params array overloads, and [InternalCall] methods are NOT hijacked.
// Plain C# 5 so the .NET Framework csc.exe builds it.
using System;
using System.Runtime.CompilerServices;
using System.Text;

namespace UnityEngine
{
    public struct Mathf
    {
        public static float Sqrt(float f) { return (float)Math.Sqrt((double)f); }
        public static float Floor(float f) { return (float)Math.Floor((double)f); }
        public static float Ceil(float f) { return (float)Math.Ceiling((double)f); }
        public static float Round(float f) { return (float)Math.Round((double)f); }
        public static int FloorToInt(float f) { return (int)Math.Floor((double)f); }
        public static int CeilToInt(float f) { return (int)Math.Ceiling((double)f); }
        public static int RoundToInt(float f) { return (int)Math.Round((double)f); }
        public static float Abs(float f) { return Math.Abs(f); }
        public static int Abs(int value) { return Math.Abs(value); }
        public static float Min(float a, float b) { return a < b ? a : b; }
        public static int Min(int a, int b) { return a < b ? a : b; }
        public static float Min(params float[] values)
        {
            int n = values.Length;
            if (n == 0) return 0f;
            float m = values[0];
            for (int i = 1; i < n; i++) if (values[i] < m) m = values[i];
            return m;
        }
        public static float Max(float a, float b) { return a > b ? a : b; }
        public static int Max(int a, int b) { return a > b ? a : b; }
        public static float Clamp(float value, float min, float max)
        {
            if (value < min) value = min;
            else if (value > max) value = max;
            return value;
        }
        public static int Clamp(int value, int min, int max)
        {
            if (value < min) value = min;
            else if (value > max) value = max;
            return value;
        }
        public static float Clamp01(float value)
        {
            if (value < 0f) return 0f;
            if (value > 1f) return 1f;
            return value;
        }
        public static float Sign(float f) { return f >= 0f ? 1f : -1f; }
        public static float Lerp(float a, float b, float t) { return a + (b - a) * Clamp01(t); }
        public static float LerpUnclamped(float a, float b, float t) { return a + (b - a) * t; }
        public static float InverseLerp(float a, float b, float value)
        {
            if (a != b) return Clamp01((value - a) / (b - a));
            return 0f;
        }

        // Non-intrinsified methods (must NOT be hijacked).
        public static float Sin(float f) { return (float)Math.Sin((double)f); }
        public static float Cos(float f) { return (float)Math.Cos((double)f); }

        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern float PerlinNoise(float x, float y);
    }
}

namespace MathfFixture
{
    public static class Probe
    {
        // Mutable statics so neither csc nor g++ constant-folds the test cases.
        public static float Zero = 0.0f;
        public static float NegZero = -0.0f;
        public static float One = 1.0f;
        public static float Two = 2.0f;
        public static float NaN = float.NaN;
        public static float PosInf = float.PositiveInfinity;
        public static float NegInf = float.NegativeInfinity;
        public static float MinSubnormal = float.Epsilon;
        public static float NegMinSubnormal = -float.Epsilon;

        // Lerp mono-vs-ieee32 discriminator:
        // a = 1.0f, b = 1.0f + 2*2^-24 (exact), t = 0.75f:
        // In float32: b - a = 2*2^-24, (b - a)*0.75f = 1.5*2^-24, a + 1.5*2^-24 rounds to 1.0f + 2^-23 (0x3F800001).
        // Better: a = 1.0f, b = 1.0f + 2^-23 (1.00000012f), t = 0.5f -> exact 0.5 ULP tie!
        // With a = 0.016f, b = 0.416f + 0.016f? Let's use a = 1.0f, b = 1.0f + 2^-23, t = 0.3f?
        // Simplest: a = 0.1f, b = 0.3f, t = 0.3f (non-exact intermediate (b-a) and (b-a)*t differ in bit 24 between float32 and double!).
        public static float MonoA = 0.1f;
        public static float MonoB = 100.3f;
        public static float MonoT = 0.33333334f;

        private static string _sideLog = "";
        private static float TraceF(string tag, float val) { _sideLog += tag; return val; }
        private static int TraceI(string tag, int val) { _sideLog += tag; return val; }

        private static uint Bits(float f)
        {
            byte[] b = BitConverter.GetBytes(f);
            return BitConverter.ToUInt32(b, 0);
        }

        private static float FromBits(uint u)
        {
            return BitConverter.ToSingle(BitConverter.GetBytes(u), 0);
        }

        // Dedicated NoInlining wrappers so mathf_intrinsics_test.py can inspect generated C++ for each call shape.
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float CallSqrt(float x) { return UnityEngine.Mathf.Sqrt(x); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float CallFloor(float x) { return UnityEngine.Mathf.Floor(x); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float CallCeil(float x) { return UnityEngine.Mathf.Ceil(x); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float CallRound(float x) { return UnityEngine.Mathf.Round(x); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static int CallFloorToInt(float x) { return UnityEngine.Mathf.FloorToInt(x); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static int CallCeilToInt(float x) { return UnityEngine.Mathf.CeilToInt(x); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static int CallRoundToInt(float x) { return UnityEngine.Mathf.RoundToInt(x); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float CallAbsF(float x) { return UnityEngine.Mathf.Abs(x); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static int CallAbsI(int x) { return UnityEngine.Mathf.Abs(x); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float CallMinF(float a, float b) { return UnityEngine.Mathf.Min(a, b); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static int CallMinI(int a, int b) { return UnityEngine.Mathf.Min(a, b); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float CallMaxF(float a, float b) { return UnityEngine.Mathf.Max(a, b); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static int CallMaxI(int a, int b) { return UnityEngine.Mathf.Max(a, b); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float CallClampF(float v, float lo, float hi) { return UnityEngine.Mathf.Clamp(v, lo, hi); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static int CallClampI(int v, int lo, int hi) { return UnityEngine.Mathf.Clamp(v, lo, hi); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float CallClamp01(float v) { return UnityEngine.Mathf.Clamp01(v); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float CallSign(float v) { return UnityEngine.Mathf.Sign(v); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float CallLerp(float a, float b, float t) { return UnityEngine.Mathf.Lerp(a, b, t); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float CallLerpUnclamped(float a, float b, float t) { return UnityEngine.Mathf.LerpUnclamped(a, b, t); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float CallInverseLerp(float a, float b, float v) { return UnityEngine.Mathf.InverseLerp(a, b, v); }

        // Non-intrinsified call targets for codegen verification.
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float CallSinCos(float x) { return UnityEngine.Mathf.Sin(x) + UnityEngine.Mathf.Cos(x); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float CallMinParams(float[] xs) { return UnityEngine.Mathf.Min(xs); }
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float CallPerlin(float x, float y) { return UnityEngine.Mathf.PerlinNoise(x, y); }

        // Nested intrinsic calls to ensure unique temporaries and zero shadowing.
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float CallNested(float a, float b, float c, float d)
        {
            float c1 = UnityEngine.Mathf.Clamp(UnityEngine.Mathf.Clamp(a, b, c), 0.0f, d);
            float i1 = UnityEngine.Mathf.InverseLerp(UnityEngine.Mathf.InverseLerp(0.0f, 10.0f, 5.0f), 1.0f, 0.75f);
            float l1 = UnityEngine.Mathf.Lerp(UnityEngine.Mathf.Min(a, b), UnityEngine.Mathf.Max(c, d), i1);
            return c1 + l1;
        }

        private static bool SameFloatBits(float a, float b)
        {
            if (float.IsNaN(a) && float.IsNaN(b)) return true;
            return Bits(a) == Bits(b);
        }

        private static int CheckUnaryParity()
        {
            uint[] special = new uint[]
            {
                0x00000000u, 0x80000000u, // +0, -0
                0x00000001u, 0x80000001u, // +/- min subnormal
                0x007FFFFFu, 0x807FFFFFu, // +/- max subnormal
                0x00800000u, 0x80800000u, // +/- min normal
                0x3EFFFFFFu, 0x3F000000u, 0x3F000001u, // around +0.5
                0xBEFFFFFFu, 0xBF000000u, 0xBF000001u, // around -0.5
                0x3F7FFFFFu, 0x3F800000u, 0x3F800001u, // around +1.0
                0xBF7FFFFFu, 0xBF800000u, 0xBF800001u, // around -1.0
                0x3FC00000u, 0xBFC00000u, // +/- 1.5
                0x40200000u, 0xC0200000u, // +/- 2.5
                0x40600000u, 0xC0600000u, // +/- 3.5
                0x4AFFFFFFu, 0x4B000000u, 0x4B000001u, // around 2^23 (8388608)
                0xCAFFFFFFu, 0xCB000000u, 0xCB000001u, // around -2^23
                0x4EFFFFFFu, 0x4F000000u, 0x4F000001u, // around 2^31 (int.MaxValue+1)
                0xCEFFFFFFu, 0xCF000000u, 0xCF000001u, // around -2^31 (int.MinValue)
                0x7F7FFFFFu, 0xFF7FFFFFu, // +/- FLT_MAX
                0x7F800000u, 0xFF800000u, // +/- Inf
                0x7FC00000u, 0xFFC00000u, 0x7FC00001u, // NaNs
            };

            int diffs = 0;
            // Test all special bit patterns + 4096 deterministic xorshift32 bit patterns.
            uint rng = 0x12345678u;
            int total = special.Length + 4096;
            for (int i = 0; i < total; i++)
            {
                uint u;
                if (i < special.Length)
                {
                    u = special[i];
                }
                else
                {
                    rng ^= rng << 13;
                    rng ^= rng >> 17;
                    rng ^= rng << 5;
                    u = rng;
                }
                float f = FromBits(u);
                double d = (double)f;

                if (!SameFloatBits(CallSqrt(f), (float)Math.Sqrt(d))) diffs++;
                if (!SameFloatBits(CallFloor(f), (float)Math.Floor(d))) diffs++;
                if (!SameFloatBits(CallCeil(f), (float)Math.Ceiling(d))) diffs++;
                if (!SameFloatBits(CallRound(f), (float)Math.Round(d))) diffs++;
                if (!SameFloatBits(CallAbsF(f), Math.Abs(f))) diffs++;
                if (CallFloorToInt(f) != (int)Math.Floor(d)) diffs++;
                if (CallCeilToInt(f) != (int)Math.Ceiling(d)) diffs++;
                if (CallRoundToInt(f) != (int)Math.Round(d)) diffs++;
            }
            return diffs;
        }

        private static int CheckEdgeCases()
        {
            int fail = 0;

            // Round ties-to-even (banker's rounding)
            if (CallRound(0.5f) != 0.0f || Bits(CallRound(0.5f)) != 0x00000000u) fail |= 1 << 0;
            if (CallRound(-0.5f) != 0.0f || Bits(CallRound(-0.5f)) != 0x80000000u) fail |= 1 << 1;
            if (CallRound(1.5f) != 2.0f || CallRound(2.5f) != 2.0f || CallRound(3.5f) != 4.0f) fail |= 1 << 2;
            if (CallRound(-1.5f) != -2.0f || CallRound(-2.5f) != -2.0f || CallRound(-3.5f) != -4.0f) fail |= 1 << 3;
            if (CallRoundToInt(0.5f) != 0 || CallRoundToInt(1.5f) != 2 || CallRoundToInt(2.5f) != 2) fail |= 1 << 4;
            if (CallRoundToInt(-0.5f) != 0 || CallRoundToInt(-1.5f) != -2 || CallRoundToInt(-2.5f) != -2) fail |= 1 << 5;

            // Abs(int): normal + OverflowException on int.MinValue
            if (CallAbsI(-42) != 42 || CallAbsI(42) != 42 || CallAbsI(0) != 0) fail |= 1 << 6;
            bool absOverflow = false;
            try { int x = CallAbsI(int.MinValue); if (x == 0) fail |= 1 << 7; }
            catch (OverflowException) { absOverflow = true; }
            if (!absOverflow) fail |= 1 << 7;

            // Min / Max float: Unity's exact `a < b ? a : b` / `a > b ? a : b` NaN and signed-zero rules
            if (CallMinF(NaN, 1.0f) != 1.0f) fail |= 1 << 8;
            if (!float.IsNaN(CallMinF(1.0f, NaN))) fail |= 1 << 9;
            if (Bits(CallMinF(NegZero, Zero)) != Bits(Zero)) fail |= 1 << 10;
            if (Bits(CallMinF(Zero, NegZero)) != Bits(NegZero)) fail |= 1 << 11;
            if (CallMaxF(NaN, 1.0f) != 1.0f) fail |= 1 << 12;
            if (!float.IsNaN(CallMaxF(1.0f, NaN))) fail |= 1 << 13;
            if (Bits(CallMaxF(NegZero, Zero)) != Bits(Zero)) fail |= 1 << 14;
            if (Bits(CallMaxF(Zero, NegZero)) != Bits(NegZero)) fail |= 1 << 15;
            if (CallMinI(10, -3) != -3 || CallMaxI(10, -3) != 10) fail |= 1 << 16;

            // Clamp float & int: normal, NaN, -0.0f, and min > max (must NOT throw!)
            if (CallClampF(5.0f, 10.0f, 2.0f) != 10.0f) fail |= 1 << 17;
            if (CallClampF(15.0f, 10.0f, 2.0f) != 2.0f) fail |= 1 << 18;
            if (!float.IsNaN(CallClampF(NaN, 0.0f, 1.0f))) fail |= 1 << 19;
            if (Bits(CallClampF(NegZero, Zero, One)) != Bits(NegZero)) fail |= 1 << 20;
            if (CallClampI(5, 10, 2) != 10 || CallClampI(15, 10, 2) != 2 || CallClampI(3, 1, 5) != 3) fail |= 1 << 21;

            // Clamp01: <0, >1, -0.0f preserved, neg subnormal -> +0.0f, NaN -> NaN
            if (Bits(CallClamp01(NegZero)) != Bits(NegZero)) fail |= 1 << 22;
            if (Bits(CallClamp01(NegMinSubnormal)) != Bits(Zero)) fail |= 1 << 23;
            if (CallClamp01(-5.0f) != 0.0f || CallClamp01(5.0f) != 1.0f || CallClamp01(0.25f) != 0.25f) fail |= 1 << 24;
            if (!float.IsNaN(CallClamp01(NaN))) fail |= 1 << 25;

            // Sign: +0 -> 1, -0 -> 1, +Inf -> 1, -Inf -> -1, NaN -> -1
            if (CallSign(Zero) != 1.0f || CallSign(NegZero) != 1.0f || CallSign(PosInf) != 1.0f) fail |= 1 << 26;
            if (CallSign(-0.001f) != -1.0f || CallSign(NegInf) != -1.0f || CallSign(NaN) != -1.0f) fail |= 1 << 27;

            // Lerp / LerpUnclamped / InverseLerp
            if (CallLerp(10.0f, 20.0f, -1.0f) != 10.0f || CallLerp(10.0f, 20.0f, 2.0f) != 20.0f || CallLerp(10.0f, 20.0f, 0.25f) != 12.5f) fail |= 1 << 28;
            if (CallLerpUnclamped(10.0f, 20.0f, 2.0f) != 30.0f || CallLerpUnclamped(10.0f, 20.0f, -0.5f) != 5.0f) fail |= 1 << 29;
            if (CallInverseLerp(5.0f, 5.0f, 5.0f) != 0.0f || CallInverseLerp(PosInf, PosInf, 0.0f) != 0.0f) fail |= 1 << 30;
            if (CallInverseLerp(10.0f, 20.0f, 15.0f) != 0.5f || CallInverseLerp(20.0f, 10.0f, 15.0f) != 0.5f || !float.IsNaN(CallInverseLerp(NaN, 1.0f, 0.5f))) fail |= 1 << 31;

            return fail;
        }

        private static string CheckSideEffects()
        {
            _sideLog = "";
            float r1 = UnityEngine.Mathf.Min(TraceF("a", 2f), TraceF("b", 1f));
            float r2 = UnityEngine.Mathf.Max(TraceF("c", 2f), TraceF("d", 3f));
            int r3 = UnityEngine.Mathf.Min(TraceI("e", 5), TraceI("f", 2));
            int r4 = UnityEngine.Mathf.Max(TraceI("g", 5), TraceI("h", 8));
            float r5 = UnityEngine.Mathf.Clamp(TraceF("i", 5f), TraceF("j", 1f), TraceF("k", 3f));
            int r6 = UnityEngine.Mathf.Clamp(TraceI("l", 5), TraceI("m", 1), TraceI("n", 3));
            float r7 = UnityEngine.Mathf.Clamp01(TraceF("o", 0.5f));
            float r8 = UnityEngine.Mathf.Sign(TraceF("p", -2f));
            float r9 = UnityEngine.Mathf.Lerp(TraceF("q", 0f), TraceF("r", 10f), TraceF("s", 0.5f));
            float r10 = UnityEngine.Mathf.LerpUnclamped(TraceF("t", 0f), TraceF("u", 10f), TraceF("v", 2f));
            float r11 = UnityEngine.Mathf.InverseLerp(TraceF("w", 0f), TraceF("x", 10f), TraceF("y", 5f));
            if (r1 + r2 + r3 + r4 + r5 + r6 + r7 + r8 + r9 + r10 + r11 < -99999f) return "impossible";
            return _sideLog;
        }

        private static int CheckDelegates()
        {
            Func<float, float> dSqrt = UnityEngine.Mathf.Sqrt;
            Func<float, float> dFloor = UnityEngine.Mathf.Floor;
            Func<float, float> dCeil = UnityEngine.Mathf.Ceil;
            Func<float, float> dRound = UnityEngine.Mathf.Round;
            Func<float, int> dF2I = UnityEngine.Mathf.FloorToInt;
            Func<float, int> dC2I = UnityEngine.Mathf.CeilToInt;
            Func<float, int> dR2I = UnityEngine.Mathf.RoundToInt;
            Func<float, float> dAbsF = UnityEngine.Mathf.Abs;
            Func<int, int> dAbsI = UnityEngine.Mathf.Abs;
            Func<float, float, float> dMinF = UnityEngine.Mathf.Min;
            Func<int, int, int> dMinI = UnityEngine.Mathf.Min;
            Func<float, float, float> dMaxF = UnityEngine.Mathf.Max;
            Func<int, int, int> dMaxI = UnityEngine.Mathf.Max;
            Func<float, float, float, float> dClampF = UnityEngine.Mathf.Clamp;
            Func<int, int, int, int> dClampI = UnityEngine.Mathf.Clamp;
            Func<float, float> dClamp01 = UnityEngine.Mathf.Clamp01;
            Func<float, float> dSign = UnityEngine.Mathf.Sign;
            Func<float, float, float, float> dLerp = UnityEngine.Mathf.Lerp;
            Func<float, float, float, float> dLerpU = UnityEngine.Mathf.LerpUnclamped;
            Func<float, float, float, float> dInvLerp = UnityEngine.Mathf.InverseLerp;

            int ok = 0;
            if (dSqrt(9.0f) == 3.0f) ok++;
            if (dFloor(-1.2f) == -2.0f) ok++;
            if (dCeil(1.2f) == 2.0f) ok++;
            if (dRound(2.5f) == 2.0f) ok++;
            if (dF2I(-1.2f) == -2) ok++;
            if (dC2I(1.2f) == 2) ok++;
            if (dR2I(3.5f) == 4) ok++;
            if (dAbsF(-3.5f) == 3.5f) ok++;
            if (dAbsI(-7) == 7) ok++;
            if (dMinF(4.0f, 2.0f) == 2.0f) ok++;
            if (dMinI(4, 2) == 2) ok++;
            if (dMaxF(4.0f, 2.0f) == 4.0f) ok++;
            if (dMaxI(4, 2) == 4) ok++;
            if (dClampF(5.0f, 1.0f, 3.0f) == 3.0f) ok++;
            if (dClampI(5, 1, 3) == 3) ok++;
            if (dClamp01(1.5f) == 1.0f) ok++;
            if (dSign(NaN) == -1.0f) ok++;
            if (dLerp(0.0f, 10.0f, 0.25f) == 2.5f) ok++;
            if (dLerpU(0.0f, 10.0f, 1.5f) == 15.0f) ok++;
            if (dInvLerp(0.0f, 10.0f, 2.5f) == 0.25f) ok++;
            return ok;
        }

        public static string Run()
        {
            var sb = new StringBuilder();
            sb.Append("unary_diffs=").Append(CheckUnaryParity()).Append('\n');
            sb.Append("edge_fail=").Append(CheckEdgeCases()).Append('\n');
            sb.Append("side_log=").Append(CheckSideEffects()).Append('\n');
            sb.Append("delegates_ok=").Append(CheckDelegates()).Append('\n');
            sb.Append("nested=").Append(Bits(CallNested(2.0f, 1.0f, 5.0f, 4.0f)).ToString("X8")).Append('\n');
            sb.Append("params_min=").Append(Bits(CallMinParams(new float[] { 3.0f, -2.0f, 5.0f })).ToString("X8")).Append('\n');
            sb.Append("sincos=").Append(Bits(CallSinCos(1.25f)).ToString("X8")).Append('\n');

            // Verify Lerp / LerpUnclamped / InverseLerp match the exact current float-semantics mode
            // by comparing against inline expressions compiled under the same mode.
            float lerpGot = CallLerp(MonoA, MonoB, MonoT);
            float lerpExp = MonoA + (MonoB - MonoA) * MonoT;
            float lerpUGot = CallLerpUnclamped(MonoA, MonoB, MonoT);
            float invGot = CallInverseLerp(MonoA, MonoB, 33.4f);
            float invExp = (33.4f - MonoA) / (MonoB - MonoA);
            sb.Append("mono_lerp_match=").Append(Bits(lerpGot) == Bits(lerpExp) ? 1 : 0).Append('\n');
            sb.Append("mono_lerpu_match=").Append(Bits(lerpUGot) == Bits(lerpExp) ? 1 : 0).Append('\n');
            sb.Append("mono_inv_match=").Append(Bits(invGot) == Bits(invExp) ? 1 : 0).Append('\n');
            sb.Append("lerp_bits=").Append(Bits(lerpGot).ToString("X8")).Append('\n');
            return sb.ToString();
        }
    }
}
