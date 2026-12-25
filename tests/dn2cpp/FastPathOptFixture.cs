// Synthetic fixture for tests/dn2cpp/fastpath_opt_test.py: verifies codegen and exact
// .NET runtime semantics for Batch A-1 dn2cpp fast-path optimizations:
//   1. Fast interface dispatch (direct, inherited, explicit, diamond, generic/variant,
//      arrays IList<T>/IEnumerable<object>, boxed value types, invalid casts).
//   2. Inline dn2cpp_byref_load_ref fast path (before and after raw MD CultureInfo[,]).
//   3. Unsigned single-branch dn2cpp_bounds_check + no duplicate check in EmitLdelemPrim.
//   4. Compile-time sizeof(T) dn2cpp_elem_addr_t<T> (primitives, enums, structs, ref structs).
//   5. Exact-type inline fast paths in array_check_store_ref, isinst, castclass, unbox.
//   6. Pointer-free atomic allocation in dn2cpp_box(..., dn2cpp_no_gc_refs) and
//      dn2cpp_alloc_atomic_zero for pointer-free classes (zero-init + GC retention).
//   7. Entry-block dominating .cctor guard deduplication (and preservation of lazy/try guards).
//   8. Float/double -> integer saturation & NaN/boundary semantics.
using System;
using System.Collections;
using System.Collections.Generic;
using System.Globalization;
using System.Runtime.CompilerServices;
using System.Text;

namespace FastPathOptFixture
{
    public enum ByteEnum : byte { A = 1, B = 200 }
    public enum ShortEnum : short { Neg = -1234, Pos = 4321 }
    public enum LongEnum : long { Big = 0x123456789ABCL }
    public enum IntEnum : int { Zero = 0, FortyTwo = 42 }

    public struct Vec3
    {
        public float X;
        public float Y;
        public float Z;

        public Vec3(float x, float y, float z)
        {
            X = x;
            Y = y;
            Z = z;
        }
    }

    public struct NamedVec
    {
        public string Tag;
        public Vec3 Pos;

        public NamedVec(string tag, Vec3 pos)
        {
            Tag = tag;
            Pos = pos;
        }
    }

    public struct NestedRefStruct
    {
        public int Id;
        public NamedVec Inner;
    }

    // ---- Interface dispatch hierarchy ----

    public interface IAlpha
    {
        int GetA();
    }

    public interface IBeta
    {
        int GetB();
    }

    public interface IDiamond : IAlpha, IBeta
    {
        int GetD();
    }

    public interface IOut<out T>
    {
        T Produce();
    }

    public interface IIn<in T>
    {
        int Consume(T x);
    }

    public class BaseAnimal : IAlpha
    {
        public virtual int GetA() { return 10; }
    }

    public class DerivedCat : BaseAnimal, IBeta, IDiamond
    {
        public override int GetA() { return 20; }
        public int GetB() { return 30; }
        int IBeta.GetB() { return 31; }
        public int GetD() { return 40; }
    }

    public class SiblingDog : BaseAnimal
    {
        public override int GetA() { return 25; }
    }

    public class CatProducer : IOut<DerivedCat>
    {
        public DerivedCat Produce() { return new DerivedCat(); }
    }

    public class AnimalConsumer : IIn<BaseAnimal>
    {
        public int Consume(BaseAnimal x) { return x.GetA(); }
    }

    public struct StructWorker : IAlpha
    {
        public int V;
        public int GetA() { return V + 5; }
    }

    // ---- Pointer-free vs ref-containing classes (newobj atomic_zero vs scanned) ----

    public class ScalarNode
    {
        public int I;
        public float F;
        public long L;
        public Vec3 V;
        public bool B;

        [MethodImpl(MethodImplOptions.NoInlining)]
        public ScalarNode() { }
    }

    public class DerivedScalar : ScalarNode
    {
        public double D;

        [MethodImpl(MethodImplOptions.NoInlining)]
        public DerivedScalar() { }
    }

    public class RefHolder
    {
        public string Payload;

        [MethodImpl(MethodImplOptions.NoInlining)]
        public RefHolder(string p) { Payload = p; }
    }

    public class DerivedFromRef : RefHolder
    {
        public int Extra;

        [MethodImpl(MethodImplOptions.NoInlining)]
        public DerivedFromRef(string p, int e) : base(p) { Extra = e; }
    }

    public class NestedRefHolder
    {
        public NestedRefStruct Data;

        [MethodImpl(MethodImplOptions.NoInlining)]
        public NestedRefHolder(string tag, int id)
        {
            Data = new NestedRefStruct
            {
                Id = id,
                Inner = new NamedVec(tag, new Vec3(1f, 2f, 3f)),
            };
        }
    }

    public class FinalizableScalar
    {
        public static int FinalizedCount;
        public int Value;

        [MethodImpl(MethodImplOptions.NoInlining)]
        public FinalizableScalar(int v) { Value = v; }

        ~FinalizableScalar()
        {
            FinalizedCount++;
        }
    }

    // ---- .cctor guard dominance test classes ----

    public static class CctorCfg
    {
        public static int Scale;
        public static int Bias;
        public static int InitCount;

        static CctorCfg()
        {
            InitCount++;
            Scale = 3;
            Bias = 7;
        }
    }

    public static class LazyCctor
    {
        public static int Value;

        static LazyCctor()
        {
            Probe.LazyInitRuns++;
            Value = 11;
        }
    }

    public static class ThrowingCctor
    {
        public static int Value;

        static ThrowingCctor()
        {
            throw new InvalidOperationException("boom");
        }
    }

    public static class Probe
    {
        public static int LazyInitRuns;

        // ---- Codegen-inspected methods ----

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float SumFloatArray(float[] arr)
        {
            float s = 0f;
            for (int i = 0; i < arr.Length; i++)
                s += arr[i];
            return s;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static double SumDoubleArray(double[] arr)
        {
            double s = 0.0;
            for (int i = 0; i < arr.Length; i++)
                s += arr[i];
            return s;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static int SumByteArray(byte[] arr)
        {
            int s = 0;
            for (int i = 0; i < arr.Length; i++)
                s += arr[i];
            return s;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static int SumShortArray(short[] arr)
        {
            int s = 0;
            for (int i = 0; i < arr.Length; i++)
                s += arr[i];
            return s;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static long SumLongArray(long[] arr)
        {
            long s = 0;
            for (int i = 0; i < arr.Length; i++)
                s += arr[i];
            return s;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float SumVec3Array(Vec3[] arr)
        {
            float s = 0f;
            for (int i = 0; i < arr.Length; i++)
                s += arr[i].X + arr[i].Y + arr[i].Z;
            return s;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static object BoxInt(int x) { return x; }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static object BoxVec3(Vec3 v) { return v; }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static object BoxNullableVec3(Vec3? v) { return v; }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static object BoxNamedVec(NamedVec nv) { return nv; }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static object BoxNestedRef(NestedRefStruct n) { return n; }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static ScalarNode MakeScalarNode() { return new ScalarNode(); }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static DerivedScalar MakeDerivedScalar() { return new DerivedScalar(); }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static RefHolder MakeRefHolder(string s) { return new RefHolder(s); }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static DerivedFromRef MakeDerivedFromRef(string s, int e) { return new DerivedFromRef(s, e); }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static NestedRefHolder MakeNestedRefHolder(string s, int id) { return new NestedRefHolder(s, id); }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static FinalizableScalar MakeFinalizableScalar(int v) { return new FinalizableScalar(v); }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static int CctorEntryDominatedLoop(int n)
        {
            int scale = CctorCfg.Scale;
            int total = 0;
            for (int i = 0; i < n; i++)
                total += i * scale + CctorCfg.Bias;
            return total;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static int CctorLazyLoopOnly(int n)
        {
            int total = 0;
            for (int i = 0; i < n; i++)
                total += LazyCctor.Value;
            return total;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static string CctorTryDoesNotDominate()
        {
            int caught1 = 0;
            int caught2 = 0;
            try
            {
                caught1 = ThrowingCctor.Value + 100;
            }
            catch (TypeInitializationException)
            {
                caught1 = 1;
            }
            try
            {
                caught2 = ThrowingCctor.Value + 100;
            }
            catch (TypeInitializationException)
            {
                caught2 = 1;
            }
            return caught1.ToString() + "," + caught2.ToString();
        }

        // ---- Byref helpers ----

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static T ReadRefGeneric<T>(ref T slot)
        {
            return slot;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static object ReadRefObj(ref object slot)
        {
            return slot;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static void WriteOutStr(out string slot, string val)
        {
            slot = val;
        }

        // ---- Test runners ----

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static string TestInterfaces()
        {
            IAlpha a1 = new BaseAnimal();
            IAlpha a2 = new DerivedCat();
            IBeta b = new DerivedCat();
            IDiamond d = new DerivedCat();
            IOut<BaseAnimal> cov = new CatProducer();
            IIn<DerivedCat> contra = new AnimalConsumer();
            IAlpha boxedStruct = new StructWorker { V = 100 };

            // Reference array covariant IEnumerable<object> + IList<string>
            IList<string> sList = new string[] { "hi", "there" };
            IEnumerable<object> covArr = new string[] { "a", "bc" };
            int covLen = 0;
            foreach (object o in covArr)
                covLen += ((string)o).Length;

            // Value array IList<int> and non-generic IList
            IList<int> iList = new int[] { 4, 5, 6 };
            IList ngList = (IList)iList;

            // Boxed int IComparable
            IComparable cmp = (IComparable)(object)10;

            // Invalid interface cast
            object dogObj = new SiblingDog();
            bool isBeta = dogObj is IBeta;
            int castFailed = 0;
            try
            {
                IBeta bad = (IBeta)dogObj;
                if (bad != null) castFailed = -1;
            }
            catch (InvalidCastException)
            {
                castFailed = 1;
            }

            return string.Format("{0},{1},{2},{3},{4},{5},{6},{7},{8},{9},{10},{11},{12}",
                a1.GetA(),
                a2.GetA(),
                b.GetB(),
                d.GetD(),
                cov.Produce().GetA(),
                contra.Consume(new DerivedCat()),
                boxedStruct.GetA(),
                sList[1],
                covLen,
                iList[2] + (int)ngList[0],
                cmp.CompareTo(5) > 0 ? 1 : 0,
                isBeta ? 1 : 0,
                castFailed);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static string TestByrefLoadRef()
        {
            // Phase 1: BEFORE any CultureInfo[,] raw MD array is allocated (fast path!)
            object o1 = "fast-ok";
            string s1 = (string)ReadRefObj(ref o1);
            string s2;
            WriteOutStr(out s2, "out-ok");
            string s3 = ReadRefGeneric(ref s2);
            string[] sarr = new string[] { "elem0", "elem1" };
            string s4 = ReadRefGeneric(ref sarr[1]);

            // Phase 2: Allocate CultureInfo[,] -> triggers dn2cpp_alloc_raw_md -> slow path!
            CultureInfo[,] ciMd = new CultureInfo[2, 2];
            ciMd[0, 1] = CultureInfo.InvariantCulture;
            ciMd[1, 0] = CultureInfo.InvariantCulture;
            CultureInfo loaded = ciMd[0, 1];
            CultureInfo loadedRef = ReadRefGeneric(ref ciMd[1, 0]);
            object boxedCi = ciMd.GetValue(0, 1);
            bool ciTypeOk = boxedCi != null && boxedCi.GetType() == typeof(CultureInfo);

            // Phase 3: Normal ref loads STILL work after raw MD flag flipped to 1!
            object o2 = "post-md-ok";
            string s5 = (string)ReadRefObj(ref o2);
            string s6 = ReadRefGeneric(ref sarr[0]);

            return string.Format("{0}|{1}|{2}|{3}|{4}|{5}|{6}|{7}|{8}",
                s1, s3, s4,
                loaded == CultureInfo.InvariantCulture ? 1 : 0,
                loadedRef == CultureInfo.InvariantCulture ? 1 : 0,
                ciTypeOk ? 1 : 0,
                s5, s6,
                boxedCi is IFormatProvider ? 1 : 0);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static int CheckBoundsInt(int[] a, int idx)
        {
            try { return a[idx]; }
            catch (NullReferenceException) { return -100; }
            catch (IndexOutOfRangeException) { return -200; }
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static float CheckBoundsFloat(float[] a, int idx)
        {
            try { return a[idx]; }
            catch (NullReferenceException) { return -100f; }
            catch (IndexOutOfRangeException) { return -200f; }
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static string TestBoundsAndElemAddr()
        {
            int[] ia = new int[] { 10, 20, 30 };
            int[] emptyI = new int[0];
            float[] fa = new float[] { 1.5f, 2.5f, 3.5f };

            string bounds = string.Format("{0},{1},{2},{3},{4},{5},{6},{7},{8},{9}",
                CheckBoundsInt(ia, 0),
                CheckBoundsInt(ia, 2),
                CheckBoundsInt(ia, -1),
                CheckBoundsInt(ia, int.MinValue),
                CheckBoundsInt(ia, 3),
                CheckBoundsInt(ia, int.MaxValue),
                CheckBoundsInt(emptyI, 0),
                CheckBoundsInt(null, -1),
                (int)CheckBoundsFloat(fa, -1),
                (int)CheckBoundsFloat(null, 0));

            // Typed arrays via dn2cpp_elem_addr_t<T>
            bool[] ba = new bool[] { true, false, true };
            byte[] u8 = new byte[] { 1, 200, 50 };
            sbyte[] i8 = new sbyte[] { -5, 10, -2 };
            short[] i16 = new short[] { -100, 200, 300 };
            ushort[] u16 = new ushort[] { 10, 50000 };
            char[] ch = new char[] { 'A', 'Z' };
            long[] i64 = new long[] { 10000000000L, -5L };
            double[] da = new double[] { 1.25, 2.75 };
            ByteEnum[] be = new ByteEnum[] { ByteEnum.A, ByteEnum.B };
            ShortEnum[] se = new ShortEnum[] { ShortEnum.Neg, ShortEnum.Pos };
            LongEnum[] le = new LongEnum[] { LongEnum.Big };

            // Mutate via stelem and ldelema
            u8[1] = 201;
            i16[0] = -99;
            fa[1] = 4.5f;
            Vec3[] va = new Vec3[3];
            va[0] = new Vec3(1f, 2f, 3f);
            va[1] = new Vec3(4f, 5f, 6f);
            va[2] = new Vec3(7f, 8f, 9f);
            va[1].Y += 10f; // ldelema on Vec3[]

            NamedVec[] nva = new NamedVec[2];
            nva[0] = new NamedVec("first", new Vec3(1f, 0f, 0f));
            nva[1] = new NamedVec("second", new Vec3(0f, 2f, 0f));

            // Array.CreateInstance cast back to typed array
            byte[] createdBytes = (byte[])Array.CreateInstance(typeof(byte), 3);
            createdBytes[0] = 7;
            createdBytes[2] = 9;
            Vec3[] createdVecs = (Vec3[])Array.CreateInstance(typeof(Vec3), 2);
            createdVecs[1] = new Vec3(3f, 4f, 5f);

            int boolSum = (ba[0] ? 1 : 0) + (ba[1] ? 2 : 0) + (ba[2] ? 4 : 0);
            int i8Sum = i8[0] + i8[1] + i8[2];
            int u16Sum = u16[0] + u16[1];
            int chSum = ch[0] + ch[1];
            int enumSum = (int)be[0] + (int)be[1] + (int)se[0] + (int)se[1];

            return string.Format("{0}|{1}|{2}|{3}|{4}|{5}|{6}|{7}|{8}|{9}|{10}|{11}|{12}|{13}",
                bounds,
                boolSum,
                SumByteArray(u8),
                i8Sum,
                SumShortArray(i16),
                u16Sum,
                chSum,
                SumLongArray(i64),
                (int)(SumFloatArray(fa) * 2f),
                (int)(SumDoubleArray(da) * 4.0),
                enumSum,
                le[0] == LongEnum.Big ? 1 : 0,
                (int)SumVec3Array(va),
                nva[0].Tag + ":" + nva[1].Tag + ":" + (createdBytes[0] + createdBytes[2]) + ":" + (int)createdVecs[1].Z);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static string TestCastsAndArrayStore()
        {
            // stelem.ref fast paths & slow paths & mismatch
            DerivedCat[] cats = new DerivedCat[3];
            cats[0] = new DerivedCat(); // exact fast path
            cats[1] = null;             // null fast path
            object[] objs = new object[3];
            objs[0] = "hello";          // object[] fast path
            objs[1] = cats[0];          // object[] fast path
            objs[2] = 123;              // boxed int -> object[] fast path
            BaseAnimal[] animals = new BaseAnimal[2];
            animals[0] = new DerivedCat(); // subtype slow path
            animals[1] = new SiblingDog();
            IAlpha[] alphas = new IAlpha[1];
            alphas[0] = new DerivedCat();  // interface array slow path

            // Covariant array type mismatch
            BaseAnimal[] covCats = cats;
            int mismatch1 = 0, mismatch2 = 0;
            try { covCats[2] = new BaseAnimal(); }
            catch (ArrayTypeMismatchException) { mismatch1 = 1; }
            try { covCats[2] = new SiblingDog(); }
            catch (ArrayTypeMismatchException) { mismatch2 = 1; }

            // isinst / castclass
            object catObj = cats[0];
            object nullObj = null;
            object baseObj = new BaseAnimal();
            bool exactIs = (catObj as DerivedCat) != null;
            bool baseIs = (catObj as BaseAnimal) != null;
            bool itfIs = (catObj as IBeta) != null;
            bool nullIs = (nullObj as DerivedCat) == null;
            bool badIs = (baseObj as DerivedCat) == null;
            DerivedCat exactCast = (DerivedCat)catObj;
            DerivedCat nullCast = (DerivedCat)nullObj;
            BaseAnimal baseCast = (BaseAnimal)catObj;
            int badCast = 0;
            try { DerivedCat x = (DerivedCat)baseObj; if (x != null) badCast = -1; }
            catch (InvalidCastException) { badCast = 1; }

            // unbox / unbox.any
            object bi = BoxInt(77);
            object bv = BoxVec3(new Vec3(9f, 8f, 7f));
            object be = (object)IntEnum.FortyTwo;
            int ui = (int)bi;
            float uvx = ((Vec3)bv).X;
            int enumAsInt = (int)be;
            IntEnum intAsEnum = (IntEnum)BoxInt(42);
            int unboxNull = 0, unboxBad = 0;
            try { int z = (int)nullObj; unboxNull = z; }
            catch (NullReferenceException) { unboxNull = 1; }
            try { uint z = (uint)bi; unboxBad = (int)z; }
            catch (InvalidCastException) { unboxBad = 1; }

            return string.Format("{0},{1},{2},{3},{4},{5},{6},{7},{8},{9},{10},{11},{12},{13},{14},{15},{16}",
                mismatch1, mismatch2,
                exactIs ? 1 : 0, baseIs ? 1 : 0, itfIs ? 1 : 0, nullIs ? 1 : 0, badIs ? 1 : 0,
                exactCast != null ? exactCast.GetA() : -1,
                nullCast == null ? 1 : 0,
                baseCast.GetA(),
                badCast,
                ui,
                (int)uvx,
                enumAsInt,
                (int)intAsEnum,
                unboxNull,
                unboxBad);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static void DirtyAtomicPool()
        {
            byte[][] junk = new byte[64][];
            for (int i = 0; i < junk.Length; i++)
            {
                byte[] b = new byte[64];
                for (int j = 0; j < b.Length; j++)
                    b[j] = 0xA5;
                junk[i] = b;
            }
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static string BuildEphemeralTag(int n)
        {
            return new string('X', 8) + "_" + n.ToString();
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static void AllocateHolders(out object boxedNamed, out object boxedNested,
            out RefHolder rh, out DerivedFromRef drh, out NestedRefHolder nrh)
        {
            boxedNamed = BoxNamedVec(new NamedVec(BuildEphemeralTag(1), new Vec3(1f, 2f, 3f)));
            boxedNested = BoxNestedRef(new NestedRefStruct
            {
                Id = 99,
                Inner = new NamedVec(BuildEphemeralTag(2), new Vec3(4f, 5f, 6f)),
            });
            rh = MakeRefHolder(BuildEphemeralTag(3));
            drh = MakeDerivedFromRef(BuildEphemeralTag(4), 44);
            nrh = MakeNestedRefHolder(BuildEphemeralTag(5), 55);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static void ChurnHeap()
        {
            for (int i = 0; i < 400; i++)
            {
                byte[] tmp = new byte[1024];
                tmp[0] = (byte)i;
                object b = BoxVec3(new Vec3(i, i + 1, i + 2));
                if (b == null) throw new Exception();
            }
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static string TestAtomicAllocAndGcRetention()
        {
            // 1. Dirty atomic freelist, collect, then allocate ScalarNode / DerivedScalar
            //    and confirm every field is strictly zero-initialized.
            DirtyAtomicPool();
            GC.Collect();
            int zeroOk = 1;
            for (int i = 0; i < 32; i++)
            {
                ScalarNode sn = MakeScalarNode();
                if (sn.I != 0 || sn.F != 0f || sn.L != 0L || sn.V.X != 0f || sn.V.Y != 0f || sn.V.Z != 0f || sn.B)
                    zeroOk = 0;
                DerivedScalar ds = MakeDerivedScalar();
                if (ds.I != 0 || ds.F != 0f || ds.L != 0L || ds.D != 0.0 || ds.B)
                    zeroOk = 0;
            }

            // 2. Box pointer-free structs & nullable structs
            object bv = BoxVec3(new Vec3(11f, 22f, 33f));
            object bnv = BoxNullableVec3(new Vec3(4f, 5f, 6f));
            object bnNull = BoxNullableVec3(null);
            Vec3 uv = (Vec3)bv;
            Vec3 unv = (Vec3)bnv;

            // 3. Allocate ref-containing boxes & classes in a separate non-inlined frame so
            //    no stack residue keeps their string fields alive; force GC + churn; verify intact!
            object boxedNamed;
            object boxedNested;
            RefHolder rh;
            DerivedFromRef drh;
            NestedRefHolder nrh;
            AllocateHolders(out boxedNamed, out boxedNested, out rh, out drh, out nrh);

            ChurnHeap();
            GC.Collect();
            GC.WaitForPendingFinalizers();
            GC.Collect();
            ChurnHeap();
            GC.Collect();

            NamedVec unNamed = (NamedVec)boxedNamed;
            NestedRefStruct unNested = (NestedRefStruct)boxedNested;
            bool refsAlive =
                unNamed.Tag == "XXXXXXXX_1" &&
                unNested.Id == 99 && unNested.Inner.Tag == "XXXXXXXX_2" &&
                rh.Payload == "XXXXXXXX_3" &&
                drh.Payload == "XXXXXXXX_4" && drh.Extra == 44 &&
                nrh.Data.Id == 55 && nrh.Data.Inner.Tag == "XXXXXXXX_5";

            // 4. Touch FinalizableScalar so its newobj is reachable & verified in codegen
            FinalizableScalar fs = MakeFinalizableScalar(123);

            return string.Format("{0},{1},{2},{3},{4},{5}",
                zeroOk,
                (int)(uv.X + uv.Y + uv.Z),
                (int)(unv.X + unv.Y + unv.Z),
                bnNull == null ? 1 : 0,
                refsAlive ? 1 : 0,
                fs.Value);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static string TestCctorGuards()
        {
            // Calling CctorLazyLoopOnly(0) must NOT run LazyCctor's .cctor!
            int zeroRes = CctorLazyLoopOnly(0);
            int lazyAfterZero = LazyInitRuns;
            int loopRes = CctorEntryDominatedLoop(4); // (0*3+7)+(1*3+7)+(2*3+7)+(3*3+7) = 7+10+13+16 = 46
            int lazyRes = CctorLazyLoopOnly(3);       // 33
            int lazyAfterThree = LazyInitRuns;
            string tryRes = CctorTryDoesNotDominate();
            return string.Format("{0},{1},{2},{3},{4},{5},{6}",
                zeroRes, lazyAfterZero, loopRes, CctorCfg.InitCount, lazyRes, lazyAfterThree, tryRes);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static int ConvI4F(float x) { return (int)x; }
        [MethodImpl(MethodImplOptions.NoInlining)]
        private static uint ConvU4F(float x) { return (uint)x; }
        [MethodImpl(MethodImplOptions.NoInlining)]
        private static int ConvI4D(double x) { return (int)x; }
        [MethodImpl(MethodImplOptions.NoInlining)]
        private static uint ConvU4D(double x) { return (uint)x; }
        [MethodImpl(MethodImplOptions.NoInlining)]
        private static short ConvI2F(float x) { return (short)x; }
        [MethodImpl(MethodImplOptions.NoInlining)]
        private static long ConvI8D(double x) { return (long)x; }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static string TestFloatToInt()
        {
            return string.Format("{0},{1},{2},{3},{4},{5},{6},{7},{8},{9},{10},{11},{12},{13}",
                ConvI4F(42.9f),
                ConvI4F(-42.9f),
                ConvI4F(float.NaN),
                ConvI4F(float.PositiveInfinity),
                ConvI4F(float.NegativeInfinity),
                ConvU4F(-0.9f),
                ConvU4F(-1.5f),
                ConvU4F(float.NaN),
                ConvU4F(float.PositiveInfinity),
                ConvI4D(2147483647.9),
                ConvI4D(-2147483648.9),
                ConvU4D(4294967295.9),
                ConvI2F(100000.0f),
                ConvI8D(1e12));
        }

        public static string Run()
        {
            var sb = new StringBuilder();
            sb.AppendLine("interfaces=" + TestInterfaces());
            sb.AppendLine("byref=" + TestByrefLoadRef());
            sb.AppendLine("bounds_elem=" + TestBoundsAndElemAddr());
            sb.AppendLine("casts_store=" + TestCastsAndArrayStore());
            sb.AppendLine("atomic_gc=" + TestAtomicAllocAndGcRetention());
            sb.AppendLine("cctor=" + TestCctorGuards());
            sb.AppendLine("conv=" + TestFloatToInt());
            return sb.ToString();
        }
    }
}
