// Synthetic fixture for tests/dn2cpp/box_elision_test.py: verifies both codegen
// (zero dn2cpp_box for null-checked/popped value-type boxes, real dn2cpp_box kept
// when a boxed object escapes) and exact .NET runtime semantics across primitives,
// structs, Nullable<T>, reference types, Dictionary<TKey, TValue>, and side effects.
using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Text;

namespace BoxElisionFixture
{
    public struct Pair : IEquatable<Pair>
    {
        public int A;
        public int B;

        public bool Equals(Pair other)
        {
            return A == other.A && B == other.B;
        }

        public override bool Equals(object obj)
        {
            if (obj is Pair)
                return Equals((Pair)obj);
            return false;
        }

        public override int GetHashCode()
        {
            return A * 397 ^ B;
        }
    }

    public static class Probe
    {
        private static int s_sideEffects;

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static int SideEffectInt()
        {
            s_sideEffects++;
            return 42;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static Pair SideEffectPair()
        {
            s_sideEffects++;
            Pair p;
            p.A = 11;
            p.B = 22;
            return p;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static int? SideEffectNullable(bool hasValue)
        {
            s_sideEffects++;
            return hasValue ? (int?)7 : (int?)null;
        }

        // ---- Null-check patterns (must elide dn2cpp_box for value types & Nullable<T>) ----

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static bool IsNullEq<T>(T x)
        {
            return x == null;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static bool IsNotNullNeq<T>(T x)
        {
            return x != null;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static bool IsNullRevEq<T>(T x)
        {
            return null == x;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static bool IsNotNullRevNeq<T>(T x)
        {
            return null != x;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static int BranchNull<T>(T x)
        {
            if (x == null)
                return 10;
            return 20;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static int BranchNotNull<T>(T x)
        {
            if (x != null)
                return 30;
            return 40;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static bool CheckSideEffectEq<T>(Func<T> f)
        {
            return f() == null;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static bool CheckSideEffectRevEq<T>(Func<T> f)
        {
            return null == f();
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static int CheckSideEffectBranch<T>(Func<T> f)
        {
            if (f() == null)
                return 1;
            return 2;
        }

        // ---- Escaping boxes (must STILL emit dn2cpp_box for value types & Nullable<T>) ----

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static object BoxAndReturn<T>(T x)
        {
            return x;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static string AcceptObject(object o)
        {
            if (o == null)
                return "null";
            return o.GetType().Name + ":" + o.ToString();
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static string BoxAndPass<T>(T x)
        {
            return AcceptObject(x);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static bool BoxIdentity<T>(T x)
        {
            object o = x;
            return o != null && object.ReferenceEquals(o, o);
        }

        // ---- Dictionary lookups (real CoreLib `box !TKey; brtrue/brfalse`) ----

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static string TestDictInt()
        {
            var d = new Dictionary<int, int>();
            d.Add(1, 100);
            d.Add(2, 200);
            int v1, v3;
            bool ok1 = d.TryGetValue(1, out v1);
            bool ok3 = d.TryGetValue(3, out v3);
            bool has2 = d.ContainsKey(2);
            bool rem2 = d.Remove(2);
            return (ok1 ? 1 : 0) + "," + v1 + "," + (ok3 ? 1 : 0) + "," + (has2 ? 1 : 0) + "," + (rem2 ? 1 : 0);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static string TestDictPair()
        {
            var d = new Dictionary<Pair, int>();
            Pair p1;
            p1.A = 3;
            p1.B = 4;
            Pair p2;
            p2.A = 5;
            p2.B = 6;
            d.Add(p1, 34);
            int v1, v2;
            bool ok1 = d.TryGetValue(p1, out v1);
            bool ok2 = d.TryGetValue(p2, out v2);
            return (ok1 ? 1 : 0) + "," + v1 + "," + (ok2 ? 1 : 0);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static string TestDictNullableInt()
        {
            var d = new Dictionary<int?, int>();
            d.Add(5, 55);
            int v5;
            bool ok5 = d.TryGetValue(5, out v5);
            bool threw = false;
            try
            {
                int vNull;
                d.TryGetValue(null, out vNull);
            }
            catch (ArgumentNullException)
            {
                threw = true;
            }
            return (ok5 ? 1 : 0) + "," + v5 + "," + (threw ? 1 : 0);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static string TestDictString()
        {
            var d = new Dictionary<string, int>();
            d.Add("k", 99);
            int vk;
            bool okk = d.TryGetValue("k", out vk);
            bool threw = false;
            try
            {
                int vNull;
                d.TryGetValue(null, out vNull);
            }
            catch (ArgumentNullException)
            {
                threw = true;
            }
            return (okk ? 1 : 0) + "," + vk + "," + (threw ? 1 : 0);
        }

        private static string B(bool v)
        {
            return v ? "1" : "0";
        }

        public static string Run()
        {
            var sb = new StringBuilder();
            Pair p;
            p.A = 3;
            p.B = 4;
            Pair? npNull = null;
            Pair? npVal = p;
            byte? nbNull = null;
            byte? nbVal = (byte)7;

            // int
            sb.AppendLine("int_eq=" + B(IsNullEq(0)) + B(IsNotNullNeq(0)) + B(IsNullRevEq(0)) + B(IsNotNullRevNeq(0)));
            sb.AppendLine("int_br=" + BranchNull(0) + "," + BranchNotNull(0));

            // struct Pair
            sb.AppendLine("pair_eq=" + B(IsNullEq(p)) + B(IsNotNullNeq(p)) + B(IsNullRevEq(p)) + B(IsNotNullRevNeq(p)));
            sb.AppendLine("pair_br=" + BranchNull(p) + "," + BranchNotNull(p));

            // Nullable<int>
            sb.AppendLine("ni_null_eq=" + B(IsNullEq<int?>(null)) + B(IsNotNullNeq<int?>(null)) + B(IsNullRevEq<int?>(null)) + B(IsNotNullRevNeq<int?>(null)));
            sb.AppendLine("ni_null_br=" + BranchNull<int?>(null) + "," + BranchNotNull<int?>(null));
            sb.AppendLine("ni_val_eq=" + B(IsNullEq<int?>(5)) + B(IsNotNullNeq<int?>(5)) + B(IsNullRevEq<int?>(5)) + B(IsNotNullRevNeq<int?>(5)));
            sb.AppendLine("ni_val_br=" + BranchNull<int?>(5) + "," + BranchNotNull<int?>(5));

            // Nullable<Pair> & sub-word Nullable<byte>
            sb.AppendLine("np_eq=" + B(IsNullEq(npNull)) + B(IsNullEq(npVal)) + B(IsNotNullNeq(npNull)) + B(IsNotNullNeq(npVal)));
            sb.AppendLine("nb_eq=" + B(IsNullEq(nbNull)) + B(IsNullEq(nbVal)) + B(IsNotNullNeq(nbNull)) + B(IsNotNullNeq(nbVal)));

            // string & object (reference types)
            sb.AppendLine("str_null_eq=" + B(IsNullEq<string>(null)) + B(IsNotNullNeq<string>(null)) + B(IsNullRevEq<string>(null)) + B(IsNotNullRevNeq<string>(null)));
            sb.AppendLine("str_null_br=" + BranchNull<string>(null) + "," + BranchNotNull<string>(null));
            sb.AppendLine("str_val_eq=" + B(IsNullEq("a")) + B(IsNotNullNeq("a")) + B(IsNullRevEq("a")) + B(IsNotNullRevNeq("a")));
            sb.AppendLine("str_val_br=" + BranchNull("a") + "," + BranchNotNull("a"));
            object oVal = new object();
            sb.AppendLine("obj_eq=" + B(IsNullEq<object>(null)) + B(IsNullEq(oVal)) + B(IsNotNullNeq<object>(null)) + B(IsNotNullNeq(oVal)));

            // Side-effecting operand expressions must STILL execute even when box is elided
            s_sideEffects = 0;
            bool se1 = CheckSideEffectEq(SideEffectInt);
            bool se2 = CheckSideEffectRevEq(SideEffectInt);
            int se3 = CheckSideEffectBranch(SideEffectInt);
            bool se4 = CheckSideEffectEq(SideEffectPair);
            bool se5 = CheckSideEffectRevEq(SideEffectPair);
            int se6 = CheckSideEffectBranch(SideEffectPair);
            bool se7 = CheckSideEffectEq(() => SideEffectNullable(false));
            bool se8 = CheckSideEffectRevEq(() => SideEffectNullable(false));
            int se9 = CheckSideEffectBranch(() => SideEffectNullable(false));
            bool se10 = CheckSideEffectEq(() => SideEffectNullable(true));
            bool se11 = CheckSideEffectRevEq(() => SideEffectNullable(true));
            int se12 = CheckSideEffectBranch(() => SideEffectNullable(true));
            sb.AppendLine("se_count=" + s_sideEffects);
            sb.AppendLine("se_vals=" + B(se1) + B(se2) + se3 + B(se4) + B(se5) + se6 + B(se7) + B(se8) + se9 + B(se10) + B(se11) + se12);

            // Escaping boxes must still allocate and preserve value/type/identity
            object bi = BoxAndReturn(42);
            object bp = BoxAndReturn(p);
            object bniNull = BoxAndReturn<int?>(null);
            object bniVal = BoxAndReturn<int?>(5);
            sb.AppendLine("esc_ret=" + (bi is int && (int)bi == 42 ? "1" : "0")
                + (bp is Pair && ((Pair)bp).A == 3 && ((Pair)bp).B == 4 ? "1" : "0")
                + (bniNull == null ? "1" : "0")
                + (bniVal is int && (int)bniVal == 5 ? "1" : "0"));
            sb.AppendLine("esc_pass=" + BoxAndPass(42) + "|" + BoxAndPass<int?>(null) + "|" + BoxAndPass<int?>(5) + "|" + BoxAndPass("hi"));
            sb.AppendLine("esc_id=" + B(BoxIdentity(42)) + B(BoxIdentity(p)) + B(BoxIdentity<int?>(null)) + B(BoxIdentity<int?>(5)));

            // Dictionaries
            sb.AppendLine("dict_int=" + TestDictInt());
            sb.AppendLine("dict_pair=" + TestDictPair());
            sb.AppendLine("dict_ni=" + TestDictNullableInt());
            sb.AppendLine("dict_str=" + TestDictString());

            return sb.ToString();
        }
    }
}
