using System;
using System.Collections;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.Serialization;
using System.Runtime.Serialization.Formatters.Binary;
using System.Text;
using System.Globalization;

namespace RadicalBridgeTest
{
    // Shaped like I2.Loc.TermData: primitive arrays and lists between strings. The primitives have no
    // class descriptors of their own, so the bridge has to give these arrays the built-in primitive
    // classes as elements, or managed_fields skips them and misreads every field after them. It is
    // the first type in this file, so the bridge meets "System.Byte[]" & co. before any plain
    // System.Byte (an enum base, a method parameter) has registered the primitive under its name.
    [Serializable]
    public class PrimitiveArrays
    {
        public string term;
        public System.DayOfWeek day;
        public System.IO.SearchOption searchOption;
        public byte[] flags;
        public int[] ints;
        public float[] floats;
        public bool[] bools;
        public List<int> intList;
        public List<float> floatList;
        public sbyte[] sbytes;
        public char[] chars;
        public short[] shorts;
        public ushort[] ushorts;
        public uint[] uints;
        public long[] longs;
        public ulong[] ulongs;
        public double[] doubles;
        public List<ushort> ushortList;
        public string[] touch;
    }
}

namespace UnityEngine
{
    [AttributeUsage(AttributeTargets.Field)]
    public sealed class SerializeField : Attribute { }

    public class Object
    {
        public IntPtr m_CachedPtr;
    }

    public class Component : Object { }
    public class Behaviour : Component { }
    public class MonoBehaviour : Behaviour { }

    // Only the managed base slot is called. The native override needs a vtable entry
    // even though no IL instruction calls its InternalCall declaration directly.
    public class ManagedScale : Object
    {
        public virtual int Scale(int value) { return value; }
    }

    public sealed class NativeScale : ManagedScale
    {
        [MethodImpl(MethodImplOptions.InternalCall)]
        public override extern int Scale(int value);
    }

    // Unity's own shape: AddComponent reads the Type fields of the attributes a class declares.
    [AttributeUsage(AttributeTargets.Class, AllowMultiple = true)]
    public sealed class RequireComponent : Attribute
    {
        public Type m_Type0;
        public Type m_Type1;
        public Type m_Type2;
        public RequireComponent(Type requiredComponent) { m_Type0 = requiredComponent; }
        public RequireComponent(Type requiredComponent, Type requiredComponent2)
        {
            m_Type0 = requiredComponent;
            m_Type1 = requiredComponent2;
        }
    }

    public class Rigidbody : Component { }
    public class SphereCollider : Component { }
}

namespace RadicalBridgeTest
{
    // An unrelated attribute that calls into the engine and then throws, like one whose constructor calls
    // AddComponent or was stripped: reading TriggerProxy's RequireComponent rows must neither run nor fail on it.
    [AttributeUsage(AttributeTargets.Class)]
    public sealed class EngineCallingAttribute : Attribute
    {
        public EngineCallingAttribute()
        {
            UnityEngine.Debug.NativeReport("EngineCallingAttribute constructed");
            throw new InvalidOperationException("EngineCallingAttribute");
        }
    }

    // AmplifyColorTriggerProxy's attributes: two RequireComponent rows on one class, here among an unrelated one.
    [EngineCalling]
    [UnityEngine.RequireComponent(typeof(UnityEngine.SphereCollider))]
    [UnityEngine.RequireComponent(typeof(UnityEngine.Rigidbody), typeof(UnityEngine.SphereCollider))]
    public class TriggerProxy : UnityEngine.MonoBehaviour
    {
        public static Type Probe() { return typeof(TriggerProxy); }
    }
}

namespace UnityEngine
{

    public static class Debug
    {
        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern int NativeAdd(int a, int b);

        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern void NativeReport(string message);

        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern int NativeLazy(int value);

        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern int NativeMissing(int value);
    }

    public struct Mathf
    {
        public static float Sqrt(float f) { return (float)Math.Sqrt((double)f); }
        public static float Clamp(float value, float min, float max) { if (value < min) value = min; else if (value > max) value = max; return value; }
        public static float Clamp01(float value) { if (value < 0f) return 0f; if (value > 1f) return 1f; return value; }
        public static float Lerp(float a, float b, float t) { return a + (b - a) * Clamp01(t); }
        public static int FloorToInt(float f) { return (int)Math.Floor((double)f); }
    }

    // Engine icalls on nested types: Radical registers them as Ns.Outer/Inner::Method(params), with
    // nested parameter types spelled the same way.
    public sealed class ParticleSystem : Component
    {
        public enum Mode { Off, On }

        public static class MainModule
        {
            [MethodImpl(MethodImplOptions.InternalCall)]
            public static extern int NestedScale(int v, Mode mode);

            [MethodImpl(MethodImplOptions.InternalCall)]
            public static extern int NestedScale(int v);
        }
    }
}

namespace RadicalBridgeTestRoot
{
    [Serializable]
    public class UniqueRoot
    {
        private string _rootSecret;
        public void SetRoot(string s) { _rootSecret = s; }
        public string GetRootSecret() { return _rootSecret; }
    }
}

namespace RadicalBridgeTestA
{
    [Serializable]
    public class DupBase : RadicalBridgeTestRoot.UniqueRoot
    {
        private string _secret;
        private int hiddenX;
        protected int protVal;
        internal int intVal;

        public void SetA(string s, int hx, int p, int i) { _secret = s; hiddenX = hx; protVal = p; intVal = i; }
        public string GetASecret() { return _secret; }
        public int GetAHiddenX() { return hiddenX; }
        public int GetAProt() { return protVal; }
        public int GetAInt() { return intVal; }
    }
}

namespace RadicalBridgeTestB
{
    [Serializable]
    public class DupBase : RadicalBridgeTestA.DupBase
    {
        private string _secret;
        protected int hiddenX;
        protected int protValB;

        public void SetB(string s, int hx, int p) { _secret = s; hiddenX = hx; protValB = p; }
        public string GetBSecret() { return _secret; }
        public int GetBHiddenX() { return hiddenX; }
        public int GetBProt() { return protValB; }
    }
}

namespace RadicalBridgeTest
{
    public enum DamageKind : int
    {
        None = 0,
        Fire = 1,
        Plasma = 7,
    }

    public enum SmallFlag : byte
    {
        Off = 0,
        On = 42,
    }

    public enum WideMask : long
    {
        Zero = 0,
        Big = 0x123456789ABCDEFL,
    }

    [Serializable]
    public struct PointStruct
    {
        public int x;
        public float y;
        public string tag;
        public SmallFlag flag;
    }

    public class NotSerializableDummy
    {
        public int nope = 1;
    }

    [Serializable]
    public class GraphNode
    {
        public string name;
        public GraphNode next;
    }

    [Serializable]
    public class BaseSaveRecord
    {
        public int basePublic;
        private int _secretBase;
        public string shadowed;

        public void SetBaseSecret(int v) { _secretBase = v; }
        public int GetBaseSecret() { return _secretBase; }
    }

    [Serializable]
    public class DerivedSaveRecord : BaseSaveRecord
    {
        public new string shadowed;
        public int derivedVal;
    }

    [Serializable]
    public class CollidingLeaf : RadicalBridgeTestB.DupBase
    {
        public int leafVal;
    }

    [Serializable]
    public class VersionV1
    {
        public int version;
        public string kept;
        public int addedLater;
    }

    [Serializable]
    public class VersionV2
    {
        public int version;
        public string kept;
        public int extraRemovedInt;
        public string extraRemovedStr;
        public SerializedStats extraRemovedObj;
    }

    [Serializable]
    public class FullSavePayload
    {
        [Serializable]
        public class NestedEntry
        {
            public string key;
            public int count;
        }

        // All primitives
        public bool fBoolT;
        public bool fBoolF;
        public byte fByte;
        public sbyte fSByte;
        public short fShort;
        public ushort fUShort;
        public int fInt;
        public uint fUInt;
        public long fLong;
        public ulong fULong;
        public float fFloat;
        public double fDouble;
        public char fCharAscii;
        public DateTime fDateTime;
        public TimeSpan fTimeSpan;
        public decimal fDecimal;

        // Strings
        public string sAscii;
        public string sUtf8;
        public string sEmpty;
        public string sNull;

        // Enums & structs
        public DamageKind eInt;
        public SmallFlag eByte;
        public WideMask eLong;
        public PointStruct pt;
        public NestedEntry nested;

        // NonSerialized must be skipped
        [NonSerialized]
        public int transientInt;
        [NonSerialized]
        public string transientStr;

        // Shared object references (identity preserved)
        public GraphNode sharedA;
        public GraphNode sharedB;

        // Inherited fields (including private base + shadowed + colliding ancestor names)
        public DerivedSaveRecord derived;
        public CollidingLeaf colliding;

        // Nullable<T> fields (null and populated, primitive, enum, and struct)
        public int? nullInt;
        public int? popInt;
        public DamageKind? nullEnum;
        public DamageKind? popEnum;
        public PointStruct? nullStruct;
        public PointStruct? popStruct;

        // 1D, jagged, and 2D arrays
        public int[] arrInt;
        public bool[] arrBool;
        public byte[] arrByte;
        public string[] arrStr;
        public object[] arrObj;
        public PointStruct[] arrStruct;
        public DamageKind[] arrEnum;
        public int[][] jaggedInt;
        public string[][] jaggedStr;
        public int[,] rectInt;
        public bool[,] rectBool;
        public string[,] rectStr;

        // Lists
        public List<int> listInt;
        public List<string> listStr;
        public List<SerializedStats> listObj;
        public List<int> listEmpty;
    }

    [Serializable]
    public abstract class BaseSerializedData
    {
        public List<long> inheritedValues;
    }

    [Serializable]
    public sealed class DerivedSerializedData : BaseSerializedData
    {
        public int extra;
    }

    [Serializable]
    public class SerializedStats
    {
        public int maxHp;
        public DamageKind kind;
        public SmallFlag flag;
    }

    // The GC checks (host_test.cpp, step 14): a struct with references the host stores into a field through
    // il2cpp_field_set_value, and objects whose finalizers count themselves.
    public struct RefPair
    {
        public string a;
        public object b;
    }

    public class Finalizable
    {
        ~Finalizable() { System.Threading.Interlocked.Increment(ref GameBehaviour.FinalizedCount); }
    }

    // A value type with an instance method that writes its receiver and a by-ref argument.
    public struct Counter
    {
        public int Total;
        public void Add(ref int delta) { Total += delta; delta++; }
    }

    // Class enumerator exercising direct_bool0 (MoveNext) and direct_obj0 (get_Current),
    // zero-allocation hot stepping, and exception propagation out of both direct hooks.
    public sealed class DirectCoroutineProbe : IEnumerator
    {
        private readonly int _limit;
        private readonly int _throwOnStep;
        private readonly bool _throwCurrent;
        private readonly string _tag;
        private int _step;
        private object _current;

        public DirectCoroutineProbe(int limit, int throwOnStep, bool throwCurrent, string tag)
        {
            _limit = limit;
            _throwOnStep = throwOnStep;
            _throwCurrent = throwCurrent;
            _tag = tag;
        }

        public bool MoveNext()
        {
            _step++;
            if (_throwOnStep > 0 && _step == _throwOnStep)
                throw new InvalidOperationException("movenext-boom");
            if (_step > _limit)
            {
                _current = null;
                return false;
            }
            _current = (_step & 1) == 1 ? (object)_tag : null;
            return true;
        }

        public object Current
        {
            get
            {
                if (_throwCurrent)
                    throw new InvalidOperationException("current-boom");
                return _current;
            }
        }

        public void Reset() { _step = 0; _current = null; }
        public int Steps { get { return _step; } }
    }

    // Class enumerator with a static constructor (.cctor) to verify lazy promotion from
    // il2cpp_runtime_invoke to direct_bool0 / direct_obj0 only after .cctor finishes.
    public sealed class CctorEnumeratorProbe : IEnumerator
    {
        public static int InitCount;
        private int _step;

        static CctorEnumeratorProbe()
        {
            InitCount++;
        }

        public bool MoveNext()
        {
            _step++;
            return _step <= 3;
        }

        public object Current { get { return _step == 1 ? "cctor-first" : null; } }
        public void Reset() { _step = 0; }
    }

    // Boxed value-type enumerator: direct_bool0 / direct_obj0 must decline value types so
    // il2cpp_runtime_invoke handles boxed-this unboxing and mutates the boxed struct in place.
    public struct StructEnumeratorProbe : IEnumerator
    {
        private int _step;
        private string _cur;

        public bool MoveNext()
        {
            _step++;
            if (_step == 1) { _cur = "s1"; return true; }
            if (_step == 2) { _cur = "s2"; return true; }
            _cur = null;
            return false;
        }

        public object Current { get { return _cur; } }
        public void Reset() { _step = 0; _cur = null; }
    }

    // Helper types for reflection discovery via AppDomain.CurrentDomain.GetAssemblies()
    // (mirrors Unity Addressables AddressablesRuntimeProperties.EvaluateProperty).
    public class RuntimePropertyBase
    {
        public static string BasePlatformTag { get { return "radical-base-prop"; } }
    }

    public class RuntimePropertyProvider : RuntimePropertyBase
    {
        public static string BuildTarget { get { return "radical-runtime-prop"; } }
    }

    public class GameBehaviour : UnityEngine.MonoBehaviour
    {
        public static int FinalizedCount;
        public RefPair pairField;
        public object exchanged;

        // Garbage with finalizers, unreachable once this returns.
        public static void MakeFinalizables(int n)
        {
            for (int i = 0; i < n; i++) new Finalizable();
        }

        // The runtime's reference-moving helpers under collections (run with RADICAL_GC_VERIFY_BARRIERS=1, the
        // missed-barrier check): sorts of reference and struct arrays with comparers, reverses, the key/value sort,
        // Interlocked on references, with allocation between them. One round a call: the host runs incremental
        // collections between rounds, so last round's arrays are marked, with clean pages, when this round moves
        // their references, and a move without its barrier shows. Returns 0, or the check that failed.
        private List<object> stressKeep;  // the host makes this object without its constructor
        private string[] stressStrs;
        private RefPair[] stressPairs;

        public int GcStressRound(int r)
        {
            if (stressKeep == null) stressKeep = new List<object>();
            var keep = stressKeep;
            if (stressStrs != null)
            {
                Array.Sort(stressStrs, (x, y) => (r & 1) == 0 ? string.CompareOrdinal(x, y) : string.CompareOrdinal(y, x));
                Array.Reverse(stressStrs);
                Array.Sort(stressPairs, (x, y) => (r & 1) == 0 ? string.CompareOrdinal(y.a, x.a) : string.CompareOrdinal(x.a, y.a));
                Array.Reverse(stressPairs);
                for (int i = 0; i < stressPairs.Length; i++) if (!(stressPairs[i].b is int[])) return 7;
            }
            var strs = new string[2000];  // larger than a page: blocks of its own
            for (int i = 0; i < strs.Length; i++) strs[i] = "s" + ((i * 7919 + r) % 1000).ToString("D4");
            Array.Sort(strs, (x, y) => string.CompareOrdinal(y, x));
            for (int i = 1; i < strs.Length; i++) if (string.CompareOrdinal(strs[i - 1], strs[i]) < 0) return 1;
            Array.Reverse(strs);
            for (int i = 1; i < strs.Length; i++) if (string.CompareOrdinal(strs[i - 1], strs[i]) > 0) return 2;

            var pairs = new RefPair[1200];
            for (int i = 0; i < pairs.Length; i++)
                pairs[i] = new RefPair { a = "p" + ((i * 31 + r) % 997).ToString("D3"), b = new int[] { i } };
            Array.Sort(pairs, (x, y) => string.CompareOrdinal(x.a, y.a));
            for (int i = 1; i < pairs.Length; i++)
                if (string.CompareOrdinal(pairs[i - 1].a, pairs[i].a) > 0 || !(pairs[i].b is int[])) return 3;
            Array.Reverse(pairs);
            if (pairs[0].a == null || !(pairs[pairs.Length - 1].b is int[])) return 4;

            var keys = new string[120];
            var items = new object[120];
            for (int i = 0; i < keys.Length; i++)
            {
                keys[i] = "k" + ((i * 13 + r) % 500).ToString("D3");
                items[i] = keys[i] + "!";
            }
            Array.Sort(keys, items, StringComparer.Ordinal);
            for (int i = 0; i < keys.Length; i++) if ((string)items[i] != keys[i] + "!") return 5;

            var list = new List<string>(strs);
            list.Sort((x, y) => string.CompareOrdinal(x, y));
            System.Threading.Interlocked.Exchange(ref exchanged, new string('x', r % 7 + 1));
            System.Threading.Interlocked.CompareExchange(ref exchanged, list, exchanged);
            if (!(exchanged is List<string>)) return 6;

            keep.Add(strs);
            keep.Add(pairs);
            stressStrs = strs;
            stressPairs = pairs;
            if (keep.Count > 40) keep.RemoveRange(0, 20);
            for (int i = 0; i < 300; i++) keep.Add(new byte[64]);
            keep.RemoveRange(keep.Count - 300, 300);
            return 0;
        }

        public static int StaticSeed = 777;
        public static string StaticTag = "dn2cpp-static";
        [ThreadStatic]
        public static int ThreadCounter;
        [ThreadStatic]
        public static string ThreadLabel;

        [UnityEngine.SerializeField]
        public int hp;

        public string label;
        public DamageKind damageKind;
        public SmallFlag smallFlag;
        public SerializedStats stats;
        public List<int> scores;
        public DerivedSerializedData derivedData;
        public PrimitiveArrays primitiveArrays;

        // TextInfo.ToTitleCase's word walk, and DefaultThreadCurrentCulture as a nullable
        // default that never overrides an explicitly assigned CurrentCulture.
        public string GlobalizationProbe()
        {
            var ti = System.Globalization.CultureInfo.InvariantCulture.TextInfo;
            var parts = new List<string>();
            foreach (string w in new[] { "hello world", "O'NEILL", "USA today", "hELLO wORLD", "rock'n'roll", "123abc DEF", "a-b c_d", "don't STOP",
                "𐐨", "a𐐨B", "hello😀world", "𠀀hello" })
            {
                var sb = new StringBuilder();
                foreach (char c in ti.ToTitleCase(w))
                    sb.Append(c < 128 ? c.ToString() : "<" + ((int)c).ToString("X4") + ">");
                parts.Add(sb.ToString());
            }
            TextInfo nullTi = null;
            Exception nullEx = null;
            try { nullTi.ToTitleCase("x"); parts.Add("no-throw"); } catch (NullReferenceException) { parts.Add("nre"); }
            try { var _ = nullEx.TargetSite; parts.Add("no-throw"); } catch (NullReferenceException) { parts.Add("nre"); }
            try { var _ = nullEx.HelpLink; parts.Add("no-throw"); } catch (NullReferenceException) { parts.Add("nre"); }
            var prev = System.Globalization.CultureInfo.CurrentCulture;
            parts.Add(System.Globalization.CultureInfo.DefaultThreadCurrentCulture == null ? "null" : "set");
            System.Globalization.CultureInfo.CurrentCulture = System.Globalization.CultureInfo.InvariantCulture;
            System.Globalization.CultureInfo.DefaultThreadCurrentCulture = System.Globalization.CultureInfo.GetCultureInfo("de-DE");
            parts.Add("[" + System.Globalization.CultureInfo.CurrentCulture.Name + "]");
            parts.Add(System.Globalization.CultureInfo.DefaultThreadCurrentCulture.Name);
            System.Globalization.CultureInfo.DefaultThreadCurrentCulture = null;
            parts.Add(System.Globalization.CultureInfo.DefaultThreadCurrentCulture == null ? "null" : "set");
            System.Globalization.CultureInfo.CurrentCulture = prev;
            string r = string.Join("|", parts);
            UnityEngine.Debug.NativeReport(r);
            return r;
        }

        // System.IO.Path's lexical members over '\' and '/' mixed, as the Windows CoreLib
        // composes them (Directory.GetFiles returns "dir\file" on every target). The
        // same cases run with a "ux0:" device prefix and a "C:" drive prefix, joined by
        // '#'. On Windows "ux0:" is an ordinary name; on the Vita it roots like "C:".
        public string PathProbe()
        {
            string r = PathProbeWith("ux0:") + "#" + PathProbeWith("C:");
            UnityEngine.Debug.NativeReport(r);
            return r;
        }

        static string PathOrNull(string s) { return s == null ? "<null>" : s; }

        static string PathProbeWith(string dev)
        {
            var parts = new List<string>();
            foreach (string p in new[] { "rubbench-saves\\slot0.sav", dev + "data/radical/rubbench-saves\\slot0.sav", "a/b\\", dev + "save.dat", "C:save.dat" })
                parts.Add(PathOrNull(Path.GetFileName(p)));
            foreach (string p in new[] { dev + "data/radical\\slot0.sav", "rubbench-saves\\slot0.sav", "a\\b/c", "/a\\b", dev + "/save.dat", dev + "data", dev })
                parts.Add(PathOrNull(Path.GetDirectoryName(p)));
            foreach (string p in new[] { dev + "data/radical.d\\slot0", "a.b\\c.sav", "a.b/c" })
                parts.Add(PathOrNull(Path.GetExtension(p)));
            foreach (string p in new[] { dev + "data\\slot0.sav", "a.b\\c", dev + "x.y" })
                parts.Add(PathOrNull(Path.GetFileNameWithoutExtension(p)));
            parts.Add(Path.Combine(dev + "data/radical", "slot0.sav"));
            parts.Add(Path.Combine(dev + "data\\", "x"));
            parts.Add(Path.Combine("a", "\\b"));
            parts.Add(Path.Combine("a/", "b"));
            parts.Add(Path.Combine("a", dev + "data/x"));
            parts.Add(Path.Combine(dev, "data"));
            parts.Add(Path.Combine(dev + "data", "radical\\saves", "slot0.sav"));
            foreach (string p in new[] { "\\a", "/a", dev + "data", "a\\b" })
                parts.Add(Path.IsPathRooted(p) ? "T" : "F");
            return string.Join("|", parts);
        }

        public int CountInheritedViaInterface()
        {
            if (derivedData == null || derivedData.inheritedValues == null) return -1;
            ICollection<long> col = derivedData.inheritedValues;
            col.Add(99L);
            return col.Count;
        }

        private int _ticks;

        public void Awake()
        {
            _ticks = 10;
            UnityEngine.Debug.NativeReport("Awake:" + hp);
        }

        public int MultiBoxedSum(int a, int b, long c, int d, DamageKind k, SmallFlag f)
        {
            GC.Collect();
            return a + b + (int)c + d + (int)k + (int)f;
        }

        public void SetThreadStatics(int counter, string lbl)
        {
            ThreadCounter = counter;
            ThreadLabel = lbl;
        }

        public int NestedIcall(int v)
        {
            return UnityEngine.ParticleSystem.MainModule.NestedScale(v, UnityEngine.ParticleSystem.Mode.On);
        }

        // Second distinct callsite to UnityEngine.Debug.NativeAdd (shares the single BSS slot
        // with FixedUpdateTick).
        public static int NativeAddSecondSite(int a, int b)
        {
            return UnityEngine.Debug.NativeAdd(a, b);
        }

        // Two distinct callsites to a lazily registered icall: host_test resolves at A, swaps the
        // registry entry, and verifies B still invokes A's cached pointer from the shared slot.
        public static int CallLazyIcallA(int v)
        {
            return UnityEngine.Debug.NativeLazy(v);
        }

        public static int CallLazyIcallB(int v)
        {
            return UnityEngine.Debug.NativeLazy(v);
        }

        public static int CallMissingIcall(int v)
        {
            return UnityEngine.Debug.NativeMissing(v);
        }

        private static int ScaleThroughBase(UnityEngine.ManagedScale target) { return target.Scale(7); }

        public static int VirtualIcall()
        {
            return ScaleThroughBase(new UnityEngine.ManagedScale()) + ScaleThroughBase(new UnityEngine.NativeScale());
        }

        // By-ref parameters through il2cpp_runtime_invoke: the host passes pointers to its own storage, and the writes
        // come back through them (a value type, a reference, a bool).
        public static void RefWrite(ref int count, ref string label, ref bool flag)
        {
            count += 5;
            label = label + "-written";
            flag = true;
        }

        // A value type's instance method through il2cpp_runtime_invoke (Counter below).
        public static int CounterProbe() { var c = new Counter(); int d = 1; c.Add(ref d); return c.Total; }

        // Coroutine / enumerator probes for direct_bool0, direct_obj0, compiler iterators,
        // boxed struct enumerators, and lazy .cctor promotion.
        public static IEnumerator MakeDirectEnumerator(int limit, int throwOnStep, bool throwCurrent)
        {
            return new DirectCoroutineProbe(limit, throwOnStep, throwCurrent, "step-tag");
        }

        public static IEnumerator MakeYieldCoroutine()
        {
            yield return null;
            yield return "yield-second";
        }

        public static IEnumerator MakeBoxedStructEnumerator()
        {
            return new StructEnumeratorProbe();
        }

        public static IEnumerator TouchCctorEnumerator()
        {
            return new CctorEnumeratorProbe();
        }

        // A parameter the typed invokers can't take (CultureInfo maps to a const intrinsic payload): its method-table
        // row has no invoker, so il2cpp_runtime_invoke must raise, not return null.
        public static int NoInvoker(CultureInfo culture)
        {
            return culture == null ? 1 : 2;
        }

        public int FixedUpdateTick(int step)
        {
            var dict = new Dictionary<string, int>();
            dict["a"] = hp;
            dict["b"] = step;
            var nums = new List<int> { 1, 2, 3, 4, 5 };
            int linqSum = nums.Where(x => (x & 1) == 1).Select(x => x * step).Sum();

            Func<int, int> closure = v => v + _ticks;
            int icallSum = UnityEngine.Debug.NativeAdd(dict["a"], dict["b"]);

            int finallyHit = 0;
            try
            {
                if (step < 0) throw new InvalidOperationException("negative");
            }
            catch (InvalidOperationException)
            {
                finallyHit = -1;
            }
            finally
            {
                finallyHit += 100;
            }

            _ticks++;
            return closure(icallSum + linqSum + finallyHit);
        }

        // Trailing-catch regression tests: methods whose IL stream ends right at the end of one
        // or more catch handlers (HandlerOffset + HandlerLength == ilBytes.Length).
        // Without closing trailing `_catchGroupEndsAt` entries after the instruction loop, the
        // emitted C++ omits `}` for `catch (Dn2CppException& __exN) { ... }` and GCC fails on
        // the immediately following function definition (`TrailingCatchAfter`).
        private static void TrailingCatchLoop(int limit, ref int acc)
        {
        loop:
            if (acc >= limit) throw new ArgumentException("done");
            try
            {
                acc++;
                if (acc == 2) throw new InvalidOperationException();
                goto loop;
            }
            catch (InvalidOperationException)
            {
                acc += 10;
                goto loop;
            }
        }

        // Nested catch-in-catch where BOTH inner and outer catch handlers end at ilBytes.Length.
        private static void NestedTrailingCatchInCatch(int limit, ref int acc)
        {
        loop:
            if (acc >= limit) throw new ArgumentException("done");
            try
            {
                acc++;
                throw new InvalidOperationException();
            }
            catch (InvalidOperationException)
            {
                try
                {
                    acc += 10;
                    if (acc < limit) throw new FormatException();
                    goto loop;
                }
                catch (FormatException)
                {
                    acc += 100;
                    goto loop;
                }
            }
        }

        // Nested try-in-try where the outer catch handler ends at ilBytes.Length.
        private static void NestedTrailingCatchInTry(ref int acc)
        {
            try
            {
                try
                {
                    acc += 1;
                    throw new InvalidOperationException();
                }
                catch (InvalidOperationException)
                {
                    acc += 10;
                    throw new FormatException();
                }
            }
            catch (FormatException)
            {
                acc += 100;
                throw;
            }
        }

        // Canonical while (true) worker loop whose last statement is try { ... } catch { }
        // (emits HandlerEnd == ilBytes.Length under /optimize+, as in Unity player builds).
        private static int TrailingCatchWhileTrue(int limit)
        {
            int acc = 0;
            while (true)
            {
                if (acc >= limit) return acc;
                try
                {
                    acc++;
                    if (acc == 2) throw new InvalidOperationException();
                }
                catch (InvalidOperationException)
                {
                    acc += 10;
                }
            }
        }

        // Must stay immediately after the trailing-catch methods so any omitted closing brace
        // breaks GCC compilation on this function definition.
        private static int TrailingCatchAfter()
        {
            return 42;
        }

        public int TrailingCatchProbe()
        {
            int acc = 0;
            bool done1 = false;
            try { TrailingCatchLoop(15, ref acc); } catch (ArgumentException) { done1 = true; }
            // 0 -> 1 -> 2 (throw -> +10 = 12) -> 13 -> 14 -> 15 (exit)
            if (!done1 || acc != 15) return 1;

            int acc2 = 0;
            bool done2 = false;
            try { NestedTrailingCatchInCatch(50, ref acc2); } catch (ArgumentException) { done2 = true; }
            // 0 -> +1 -> outer catch -> +10 = 11 (< 50 -> throw -> +100 = 111) -> loop -> >= 50 (exit)
            if (!done2 || acc2 != 111) return 2;

            int acc3 = 0;
            bool rethrown = false;
            try { NestedTrailingCatchInTry(ref acc3); } catch (FormatException) { rethrown = true; }
            if (!rethrown || acc3 != 111) return 3;

            if (TrailingCatchWhileTrue(15) != 15) return 4;
            if (TrailingCatchAfter() != 42) return 5;
            return 0;
        }

        public int LoadedAssembliesProbe()
        {
            Assembly[] first = AppDomain.CurrentDomain.GetAssemblies();
            Assembly[] second = AppDomain.CurrentDomain.GetAssemblies();
            if (first == null || first.Length == 0) return 1;
            if (first.GetType() != typeof(Assembly[])) return 2;
            if (second == null || second.Length != first.Length) return 3;
            if (object.ReferenceEquals(first, second)) return 4;

            for (int i = 0; i < first.Length; i++)
            {
                if (first[i] == null || !object.ReferenceEquals(first[i], second[i]))
                    return 5;
            }

            if (first.Where(a => a != null).Count() != first.Length) return 6;

            var seenNames = new HashSet<string>(StringComparer.Ordinal);
            Assembly userAsm = null;
            Assembly coreAsm = null;
            Type providerType = null;
            Assembly providerAsm = null;

            foreach (Assembly asm in first)
            {
                string name = asm.GetName().Name;
                if (string.IsNullOrEmpty(name) || !seenNames.Add(name))
                    return 7;
                if (name == "UnityBridgeTest") userAsm = asm;
                if (name == "System.Private.CoreLib") coreAsm = asm;
                Type found = asm.GetType("RadicalBridgeTest.RuntimePropertyProvider", false);
                if (found != null)
                {
                    providerType = found;
                    providerAsm = asm;
                }
            }

            if (userAsm == null || !object.ReferenceEquals(userAsm, typeof(GameBehaviour).Assembly)) return 8;
            if (coreAsm == null || !object.ReferenceEquals(coreAsm, typeof(object).Assembly)) return 9;
            if (providerType != typeof(RuntimePropertyProvider)) return 10;
            if (!object.ReferenceEquals(providerAsm, userAsm)) return 11;
            if (Array.IndexOf(providerAsm.GetTypes(), providerType) < 0) return 12;

            const BindingFlags flags = BindingFlags.Public | BindingFlags.Static | BindingFlags.FlattenHierarchy;
            PropertyInfo ownProp = providerType.GetProperty("BuildTarget", flags);
            if (ownProp == null || !object.Equals(ownProp.GetValue(null), "radical-runtime-prop")) return 13;

            PropertyInfo baseProp = providerType.GetProperty("BasePlatformTag", flags);
            if (baseProp == null || !object.Equals(baseProp.GetValue(null), "radical-base-prop")) return 14;

            return 0;
        }

        public void ThrowBoom()
        {
            throw new InvalidOperationException("boom-from-managed");
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static float MathfBridgeProbe(float x, float a, float b, float t)
        {
            float s = UnityEngine.Mathf.Sqrt(x);
            float c = UnityEngine.Mathf.Clamp(s, a, b);
            float l = UnityEngine.Mathf.Lerp(a, b, t);
            return c + l + (float)UnityEngine.Mathf.FloorToInt(c);
        }

        public int VerifyBinaryFormatter(string filePath)
        {
            var sharedNode = new GraphNode { name = "shared-node" };
            var derived = new DerivedSaveRecord
            {
                basePublic = 111,
                derivedVal = 222,
                shadowed = "derived-shadow",
            };
            ((BaseSaveRecord)derived).shadowed = "base-shadow";
            derived.SetBaseSecret(333);

            var colliding = new CollidingLeaf { leafVal = 909 };
            colliding.SetRoot("root-secret");
            colliding.SetA("secret-A", 101, 11, 22);
            colliding.SetB("secret-B", 202, 33);

            var payload = new FullSavePayload
            {
                fBoolT = true,
                fBoolF = false,
                fByte = 250,
                fSByte = -120,
                fShort = -32000,
                fUShort = 65000,
                fInt = -123456789,
                fUInt = 3456789012u,
                fLong = -9000000000123456789L,
                fULong = 18000000000123456789UL,
                fFloat = 3.25f,
                fDouble = 12345.6789,
                fCharAscii = 'Z',
                fDateTime = new DateTime(2026, 12, 3, 7, 30, 45, DateTimeKind.Utc),
                fTimeSpan = TimeSpan.FromMinutes(95),
                fDecimal = -123456.789m,

                sAscii = "Terminator-Save",
                sUtf8 = "\u041F\u0440\u0438\u0432\u0435\u0442 \u4E16\u754C \uD83D\uDE80",
                sEmpty = "",
                sNull = null,

                eInt = DamageKind.Plasma,
                eByte = SmallFlag.On,
                eLong = WideMask.Big,
                pt = new PointStruct { x = 10, y = -2.5f, tag = "pt-tag", flag = SmallFlag.On },
                nested = new FullSavePayload.NestedEntry { key = "level-1", count = 99 },

                transientInt = 99999,
                transientStr = "must-not-save",

                sharedA = sharedNode,
                sharedB = sharedNode,
                derived = derived,
                colliding = colliding,

                nullInt = null,
                popInt = 4242,
                nullEnum = null,
                popEnum = DamageKind.Plasma,
                nullStruct = null,
                popStruct = new PointStruct { x = 55, y = 6.25f, tag = "nullable-pt", flag = SmallFlag.On },

                arrInt = new int[] { 10, -20, 30, 40 },
                arrBool = new bool[] { true, false, true },
                arrByte = new byte[] { 0, 1, 127, 255 },
                arrStr = new string[] { "a", null, null, null, "b", "a" },
                arrObj = new object[]
                {
                    42,
                    "boxed-str",
                    null,
                    DamageKind.Fire,
                    SmallFlag.On,
                    new PointStruct { x = 7, y = 8.5f, tag = "boxed-pt", flag = SmallFlag.Off },
                    sharedNode,
                    true,
                },
                arrStruct = new PointStruct[]
                {
                    new PointStruct { x = 1, y = 1.5f, tag = "s0", flag = SmallFlag.Off },
                    new PointStruct { x = 2, y = 2.5f, tag = "s1", flag = SmallFlag.On },
                },
                arrEnum = new DamageKind[] { DamageKind.None, DamageKind.Fire, DamageKind.Plasma },
                jaggedInt = new int[][] { new int[] { 1, 2 }, null, new int[] { 3, 4, 5 } },
                jaggedStr = new string[][] { new string[] { "x", null }, new string[] { "y" } },
                rectInt = new int[,] { { 1, 2, 3 }, { 4, 5, 6 } },
                rectBool = new bool[,] { { true, false }, { false, true } },
                rectStr = new string[,] { { "r00", null }, { "r10", "r11" } },

                listInt = new List<int> { 5, 10, 15 },
                listStr = new List<string> { "alpha", null, "omega" },
                listObj = new List<SerializedStats>
                {
                    new SerializedStats { maxHp = 100, kind = DamageKind.Fire, flag = SmallFlag.On },
                    new SerializedStats { maxHp = 200, kind = DamageKind.Plasma, flag = SmallFlag.Off },
                },
                listEmpty = new List<int>(),
            };

            var bf = new BinaryFormatter();

            // 1. Round-trip via FileStream (also leaves the file on disk for tools/coverage/nrbf.py!)
            using (var fs = new FileStream(filePath, FileMode.Create, FileAccess.Write))
            {
                bf.Serialize(fs, payload);
            }

            FullSavePayload loaded;
            using (var fs = new FileStream(filePath, FileMode.Open, FileAccess.Read))
            {
                loaded = (FullSavePayload)bf.Deserialize(fs);
            }

            if (loaded == null) return 101;
            if (!loaded.fBoolT || loaded.fBoolF) return 102;
            if (loaded.fByte != 250 || loaded.fSByte != -120) return 103;
            if (loaded.fShort != -32000 || loaded.fUShort != 65000) return 104;
            if (loaded.fInt != -123456789 || loaded.fUInt != 3456789012u) return 105;
            if (loaded.fLong != -9000000000123456789L || loaded.fULong != 18000000000123456789UL) return 106;
            if (loaded.fFloat != 3.25f || loaded.fDouble != 12345.6789) return 107;
            if (loaded.fCharAscii != 'Z') return 108;
            if (loaded.fDateTime != payload.fDateTime || loaded.fDateTime.Kind != DateTimeKind.Utc) return 109;
            if (loaded.fTimeSpan != TimeSpan.FromMinutes(95)) return 110;
            if (loaded.fDecimal != -123456.789m) return 111;

            if (loaded.sAscii != "Terminator-Save" || loaded.sUtf8 != "\u041F\u0440\u0438\u0432\u0435\u0442 \u4E16\u754C \uD83D\uDE80") return 112;
            if (loaded.sEmpty != "" || loaded.sNull != null) return 113;

            if (loaded.eInt != DamageKind.Plasma || loaded.eByte != SmallFlag.On || loaded.eLong != WideMask.Big) return 114;
            if (loaded.pt.x != 10 || loaded.pt.y != -2.5f || loaded.pt.tag != "pt-tag" || loaded.pt.flag != SmallFlag.On) return 115;
            if (loaded.nested == null || loaded.nested.key != "level-1" || loaded.nested.count != 99) return 116;

            // [NonSerialized] must NOT survive
            if (loaded.transientInt != 0 || loaded.transientStr != null) return 117;

            // Shared object identity
            if (loaded.sharedA == null || !object.ReferenceEquals(loaded.sharedA, loaded.sharedB)) return 118;
            if (loaded.sharedA.name != "shared-node") return 119;

            // Inherited + private base + shadowed fields
            if (loaded.derived == null) return 120;
            if (loaded.derived.basePublic != 111 || loaded.derived.derivedVal != 222) return 121;
            if (loaded.derived.GetBaseSecret() != 333) return 122;
            if (loaded.derived.shadowed != "derived-shadow" || ((BaseSaveRecord)loaded.derived).shadowed != "base-shadow") return 123;

            // 1D arrays
            if (loaded.arrInt == null || loaded.arrInt.Length != 4 || loaded.arrInt[1] != -20 || loaded.arrInt[3] != 40) return 124;
            if (loaded.arrBool == null || loaded.arrBool.Length != 3 || !loaded.arrBool[0] || loaded.arrBool[1] || !loaded.arrBool[2]) return 125;
            if (loaded.arrByte == null || loaded.arrByte.Length != 4 || loaded.arrByte[3] != 255) return 126;
            if (loaded.arrStr == null || loaded.arrStr.Length != 6 || loaded.arrStr[0] != "a" || loaded.arrStr[2] != null || loaded.arrStr[4] != "b" || loaded.arrStr[5] != "a") return 127;
            if (loaded.arrObj == null || loaded.arrObj.Length != 8) return 128;
            if ((int)loaded.arrObj[0] != 42 || (string)loaded.arrObj[1] != "boxed-str" || loaded.arrObj[2] != null) return 129;
            if ((DamageKind)loaded.arrObj[3] != DamageKind.Fire || (SmallFlag)loaded.arrObj[4] != SmallFlag.On) return 130;
            var boxedPt = (PointStruct)loaded.arrObj[5];
            if (boxedPt.x != 7 || boxedPt.y != 8.5f || boxedPt.tag != "boxed-pt" || boxedPt.flag != SmallFlag.Off) return 131;
            if (!object.ReferenceEquals(loaded.arrObj[6], loaded.sharedA)) return 132;
            if (!(bool)loaded.arrObj[7]) return 133;
            if (loaded.arrStruct == null || loaded.arrStruct.Length != 2 || loaded.arrStruct[1].x != 2 || loaded.arrStruct[1].tag != "s1") return 134;
            if (loaded.arrEnum == null || loaded.arrEnum.Length != 3 || loaded.arrEnum[2] != DamageKind.Plasma) return 135;

            // Jagged arrays
            if (loaded.jaggedInt == null || loaded.jaggedInt.Length != 3 || loaded.jaggedInt[0][1] != 2 || loaded.jaggedInt[1] != null || loaded.jaggedInt[2][2] != 5) return 136;
            if (loaded.jaggedStr == null || loaded.jaggedStr.Length != 2 || loaded.jaggedStr[0][0] != "x" || loaded.jaggedStr[0][1] != null || loaded.jaggedStr[1][0] != "y") return 137;

            // 2D rectangular arrays
            if (loaded.rectInt == null || loaded.rectInt.GetLength(0) != 2 || loaded.rectInt.GetLength(1) != 3) return 138;
            if (loaded.rectInt[0, 0] != 1 || loaded.rectInt[0, 2] != 3 || loaded.rectInt[1, 0] != 4 || loaded.rectInt[1, 2] != 6) return 139;
            if (loaded.rectBool == null || !loaded.rectBool[0, 0] || loaded.rectBool[0, 1] || loaded.rectBool[1, 0] || !loaded.rectBool[1, 1]) return 140;
            if (loaded.rectStr == null || loaded.rectStr[0, 0] != "r00" || loaded.rectStr[0, 1] != null || loaded.rectStr[1, 1] != "r11") return 141;

            // Lists
            if (loaded.listInt == null || loaded.listInt.Count != 3 || loaded.listInt[0] != 5 || loaded.listInt[2] != 15) return 142;
            loaded.listInt.Add(20);
            if (loaded.listInt.Count != 4 || loaded.listInt[3] != 20) return 143;
            if (loaded.listStr == null || loaded.listStr.Count != 3 || loaded.listStr[0] != "alpha" || loaded.listStr[1] != null || loaded.listStr[2] != "omega") return 144;
            if (loaded.listObj == null || loaded.listObj.Count != 2 || loaded.listObj[0].maxHp != 100 || loaded.listObj[1].kind != DamageKind.Plasma) return 145;
            if (loaded.listEmpty == null || loaded.listEmpty.Count != 0) return 146;

            // 2. Cyclic object graph via MemoryStream + UTF-8 non-ASCII char + back-to-back objects
            var cyc1 = new GraphNode { name = "c1" };
            var cyc2 = new GraphNode { name = "c2", next = cyc1 };
            cyc1.next = cyc2;
            using (var ms = new MemoryStream())
            {
                bf.Serialize(ms, cyc1);
                bf.Serialize(ms, '\u03A9');
                ms.Position = 0;
                var d1 = (GraphNode)bf.Deserialize(ms);
                var d2 = (char)bf.Deserialize(ms);
                if (d1 == null || d1.name != "c1" || d1.next == null || d1.next.name != "c2") return 201;
                if (!object.ReferenceEquals(d1.next.next, d1)) return 202;
                if (d2 != '\u03A9') return 203;
            }

            // 3. Version-tolerant deserialization (extra fields skipped, missing fields default)
            using (var ms = new MemoryStream())
            {
                var v2 = new VersionV2
                {
                    version = 2,
                    kept = "survived",
                    extraRemovedInt = 777,
                    extraRemovedStr = "gone",
                    extraRemovedObj = new SerializedStats { maxHp = 55, kind = DamageKind.Fire, flag = SmallFlag.On },
                };
                bf.Serialize(ms, v2);
                byte[] bytes = ms.ToArray();
                // Rewrite "VersionV2" -> "VersionV1" in place (same byte length!).
                byte[] find = Encoding.UTF8.GetBytes("VersionV2");
                byte[] repl = Encoding.UTF8.GetBytes("VersionV1");
                int replaced = 0;
                for (int i = 0; i <= bytes.Length - find.Length; ++i)
                {
                    bool match = true;
                    for (int j = 0; j < find.Length; ++j)
                    {
                        if (bytes[i + j] != find[j]) { match = false; break; }
                    }
                    if (match)
                    {
                        for (int j = 0; j < repl.Length; ++j) bytes[i + j] = repl[j];
                        replaced++;
                    }
                }
                if (replaced == 0) return 301;
                using (var ms2 = new MemoryStream(bytes))
                {
                    var v1 = (VersionV1)bf.Deserialize(ms2);
                    if (v1 == null || v1.version != 2 || v1.kept != "survived" || v1.addedLater != 0) return 302;
                }
            }

            // 4. Error handling: null args, non-serializable type, corrupt/truncated/huge-length streams
            bool caughtNullStreamSer = false;
            try { bf.Serialize(null, sharedNode); } catch (ArgumentNullException) { caughtNullStreamSer = true; }
            if (!caughtNullStreamSer) return 401;

            bool caughtNullGraph = false;
            try { bf.Serialize(new MemoryStream(), null); } catch (ArgumentNullException) { caughtNullGraph = true; }
            if (!caughtNullGraph) return 402;

            bool caughtNullStreamDe = false;
            try { bf.Deserialize(null); } catch (ArgumentNullException) { caughtNullStreamDe = true; }
            if (!caughtNullStreamDe) return 403;

            bool caughtNonSer = false;
            try { bf.Serialize(new MemoryStream(), new NotSerializableDummy()); } catch (SerializationException) { caughtNonSer = true; }
            if (!caughtNonSer) return 404;

            bool caughtEmpty = false;
            try { bf.Deserialize(new MemoryStream(new byte[0])); } catch (SerializationException) { caughtEmpty = true; }
            if (!caughtEmpty) return 405;

            bool caughtBadHdr = false;
            try { bf.Deserialize(new MemoryStream(new byte[] { 0xFF, 0x01, 0x02, 0x03 })); } catch (SerializationException) { caughtBadHdr = true; }
            if (!caughtBadHdr) return 406;

            bool caughtTruncated = false;
            try
            {
                byte[] full = File.ReadAllBytes(filePath);
                byte[] half = new byte[full.Length / 2];
                Array.Copy(full, half, half.Length);
                bf.Deserialize(new MemoryStream(half));
            }
            catch (SerializationException) { caughtTruncated = true; }
            if (!caughtTruncated) return 407;

            bool caughtHugeArr = false;
            try
            {
                // Valid SerializedStreamHeader + ArraySinglePrimitive with length = 0x7FFFFFFF
                byte[] bad = new byte[]
                {
                    0, 1, 0, 0, 0, 255, 255, 255, 255, 1, 0, 0, 0, 0, 0, 0, 0,
                    15, 1, 0, 0, 0, 255, 255, 255, 127, 8,
                    11
                };
                bf.Deserialize(new MemoryStream(bad));
            }
            catch (SerializationException) { caughtHugeArr = true; }
            if (!caughtHugeArr) return 408;

            // 5. Type-safety regressions: mismatched inline struct record, mismatched ref into struct slot,
            //    and mismatched inline ref record must all throw SerializationException without corrupting slots.
            bool caughtBadStructInline = false;
            try
            {
                // SerializedStreamHeader + BinaryLibrary(2, UnityBridgeTest) + ClassWithMembersAndTypes(1, FullSavePayload,
                // member "pt" of type Class) whose inline value record claims to be SerializedStats (wrong class!)
                using (var ms = new MemoryStream())
                using (var bw = new BinaryWriter(ms, Encoding.UTF8))
                {
                    bw.Write((byte)0); bw.Write(1); bw.Write(-1); bw.Write(1); bw.Write(0);
                    bw.Write((byte)12); bw.Write(2); bw.Write("UnityBridgeTest");
                    bw.Write((byte)5); bw.Write(1); bw.Write("RadicalBridgeTest.FullSavePayload");
                    bw.Write(1); bw.Write("pt");
                    bw.Write((byte)4); bw.Write("RadicalBridgeTest.PointStruct"); bw.Write(2);
                    bw.Write(2);
                    // Inline class record for wrong type (SerializedStats instead of PointStruct)
                    bw.Write((byte)5); bw.Write(-1); bw.Write("RadicalBridgeTest.SerializedStats");
                    bw.Write(1); bw.Write("maxHp");
                    bw.Write((byte)0); bw.Write((byte)8);
                    bw.Write(2);
                    bw.Write(999);
                    bw.Write((byte)11);
                    bw.Flush();
                    ms.Position = 0;
                    bf.Deserialize(ms);
                }
            }
            catch (SerializationException) { caughtBadStructInline = true; }
            if (!caughtBadStructInline) return 409;

            bool caughtBadStructRef = false;
            try
            {
                // MemberReference pointing to a SerializedStats object for value-type field "pt"
                using (var ms = new MemoryStream())
                using (var bw = new BinaryWriter(ms, Encoding.UTF8))
                {
                    bw.Write((byte)0); bw.Write(1); bw.Write(-1); bw.Write(1); bw.Write(0);
                    bw.Write((byte)12); bw.Write(2); bw.Write("UnityBridgeTest");
                    bw.Write((byte)5); bw.Write(1); bw.Write("RadicalBridgeTest.FullSavePayload");
                    bw.Write(1); bw.Write("pt");
                    bw.Write((byte)4); bw.Write("RadicalBridgeTest.PointStruct"); bw.Write(2);
                    bw.Write(2);
                    bw.Write((byte)9); bw.Write(3);
                    bw.Write((byte)5); bw.Write(3); bw.Write("RadicalBridgeTest.SerializedStats");
                    bw.Write(1); bw.Write("maxHp");
                    bw.Write((byte)0); bw.Write((byte)8);
                    bw.Write(2);
                    bw.Write(123);
                    bw.Write((byte)11);
                    bw.Flush();
                    ms.Position = 0;
                    bf.Deserialize(ms);
                }
            }
            catch (SerializationException) { caughtBadStructRef = true; }
            if (!caughtBadStructRef) return 410;

            bool caughtBadInlineRef = false;
            try
            {
                // Inline BinaryObjectString stuffed into reference field "nested" (expects NestedEntry)
                using (var ms = new MemoryStream())
                using (var bw = new BinaryWriter(ms, Encoding.UTF8))
                {
                    bw.Write((byte)0); bw.Write(1); bw.Write(-1); bw.Write(1); bw.Write(0);
                    bw.Write((byte)12); bw.Write(2); bw.Write("UnityBridgeTest");
                    bw.Write((byte)5); bw.Write(1); bw.Write("RadicalBridgeTest.FullSavePayload");
                    bw.Write(1); bw.Write("nested");
                    bw.Write((byte)4); bw.Write("RadicalBridgeTest.FullSavePayload+NestedEntry"); bw.Write(2);
                    bw.Write(2);
                    bw.Write((byte)6); bw.Write(3); bw.Write("not-a-nested-entry");
                    bw.Write((byte)11);
                    bw.Flush();
                    ms.Position = 0;
                    bf.Deserialize(ms);
                }
            }
            catch (SerializationException) { caughtBadInlineRef = true; }
            if (!caughtBadInlineRef) return 411;

            bool caughtDupId = false;
            try
            {
                // Nested class record reusing parent's object/metadata ID (1) must throw SerializationException.
                using (var ms = new MemoryStream())
                using (var bw = new BinaryWriter(ms, Encoding.UTF8))
                {
                    bw.Write((byte)0); bw.Write(1); bw.Write(-1); bw.Write(1); bw.Write(0);
                    bw.Write((byte)12); bw.Write(2); bw.Write("UnityBridgeTest");
                    bw.Write((byte)5); bw.Write(1); bw.Write("RadicalBridgeTest.FullSavePayload");
                    bw.Write(2); bw.Write("nested"); bw.Write("fInt");
                    bw.Write((byte)4); bw.Write((byte)0);
                    bw.Write("RadicalBridgeTest.FullSavePayload+NestedEntry"); bw.Write(2);
                    bw.Write((byte)8);
                    bw.Write(2);
                    // Nested record illegally reuses oid=1 while parent oid=1 is still being read!
                    bw.Write((byte)5); bw.Write(1); bw.Write("RadicalBridgeTest.FullSavePayload+NestedEntry");
                    bw.Write(1); bw.Write("count");
                    bw.Write((byte)0); bw.Write((byte)8);
                    bw.Write(2);
                    bw.Write(7);
                    bw.Write(99);
                    bw.Write((byte)11);
                    bw.Flush();
                    ms.Position = 0;
                    bf.Deserialize(ms);
                }
            }
            catch (SerializationException) { caughtDupId = true; }
            if (!caughtDupId) return 412;

            // Verify colliding ancestor hierarchy (including UniqueRoot FullName+ and B.protected hiding A.private) & Nullable<T>.
            if (loaded.colliding == null || loaded.colliding.leafVal != 909 ||
                loaded.colliding.GetRootSecret() != "root-secret" ||
                loaded.colliding.GetASecret() != "secret-A" || loaded.colliding.GetAHiddenX() != 101 ||
                loaded.colliding.GetAProt() != 11 || loaded.colliding.GetAInt() != 22 ||
                loaded.colliding.GetBSecret() != "secret-B" || loaded.colliding.GetBHiddenX() != 202 ||
                loaded.colliding.GetBProt() != 33) return 413;
            if (loaded.nullInt.HasValue || !loaded.popInt.HasValue || loaded.popInt.Value != 4242) return 414;
            if (loaded.nullEnum.HasValue || !loaded.popEnum.HasValue || loaded.popEnum.Value != DamageKind.Plasma) return 415;
            if (loaded.nullStruct.HasValue || !loaded.popStruct.HasValue ||
                loaded.popStruct.Value.x != 55 || loaded.popStruct.Value.y != 6.25f ||
                loaded.popStruct.Value.tag != "nullable-pt" || loaded.popStruct.Value.flag != SmallFlag.On) return 416;

            return 0;
        }

        public int VerifyReadExternalSave(string filePath)
        {
            var bf = new BinaryFormatter();
            FullSavePayload loaded;
            using (var fs = new FileStream(filePath, FileMode.Open, FileAccess.Read))
            {
                loaded = (FullSavePayload)bf.Deserialize(fs);
            }
            if (loaded == null) return 501;
            if (!loaded.fBoolT || loaded.fBoolF) return 502;
            if (loaded.fInt != -123456789 || loaded.fLong != -9000000000123456789L) return 503;
            if (loaded.fDouble != 12345.6789 || loaded.fCharAscii != 'Z') return 504;
            if (loaded.fDateTime != new DateTime(2026, 12, 3, 7, 30, 45, DateTimeKind.Utc)) return 505;
            if (loaded.fTimeSpan != TimeSpan.FromMinutes(95)) return 506;
            if (loaded.fDecimal != -123456.789m) return 507;
            if (loaded.sAscii != "Terminator-Save" || loaded.sUtf8 != "\u041F\u0440\u0438\u0432\u0435\u0442 \u4E16\u754C \uD83D\uDE80") return 508;
            if (loaded.eInt != DamageKind.Plasma || loaded.eByte != SmallFlag.On || loaded.eLong != WideMask.Big) return 509;
            if (loaded.pt.x != 10 || loaded.pt.tag != "pt-tag" || loaded.pt.flag != SmallFlag.On) return 510;
            if (loaded.nested == null || loaded.nested.key != "level-1" || loaded.nested.count != 99) return 511;
            if (loaded.sharedA == null || !object.ReferenceEquals(loaded.sharedA, loaded.sharedB)) return 512;
            if (loaded.derived == null || loaded.derived.basePublic != 111 || loaded.derived.derivedVal != 222 || loaded.derived.GetBaseSecret() != 333) return 513;
            if (loaded.derived.shadowed != "derived-shadow" || ((BaseSaveRecord)loaded.derived).shadowed != "base-shadow") return 521;
            if (loaded.colliding == null || loaded.colliding.leafVal != 909 ||
                loaded.colliding.GetRootSecret() != "root-secret" ||
                loaded.colliding.GetASecret() != "secret-A" || loaded.colliding.GetAHiddenX() != 101 ||
                loaded.colliding.GetAProt() != 11 || loaded.colliding.GetAInt() != 22 ||
                loaded.colliding.GetBSecret() != "secret-B" || loaded.colliding.GetBHiddenX() != 202 ||
                loaded.colliding.GetBProt() != 33) return 522;
            if (loaded.nullInt.HasValue || !loaded.popInt.HasValue || loaded.popInt.Value != 4242) return 523;
            if (loaded.nullEnum.HasValue || !loaded.popEnum.HasValue || loaded.popEnum.Value != DamageKind.Plasma) return 524;
            if (loaded.nullStruct.HasValue || !loaded.popStruct.HasValue ||
                loaded.popStruct.Value.x != 55 || loaded.popStruct.Value.y != 6.25f ||
                loaded.popStruct.Value.tag != "nullable-pt" || loaded.popStruct.Value.flag != SmallFlag.On) return 525;
            if (loaded.arrInt == null || loaded.arrInt.Length != 4 || loaded.arrInt[1] != -20) return 514;
            if (loaded.arrStr == null || loaded.arrStr.Length != 6 || loaded.arrStr[4] != "b") return 515;
            if (loaded.jaggedInt == null || loaded.jaggedInt[0][1] != 2 || loaded.jaggedInt[1] != null || loaded.jaggedInt[2][2] != 5) return 516;
            if (loaded.rectInt == null || loaded.rectInt[1, 2] != 6 || loaded.rectBool == null || !loaded.rectBool[1, 1]) return 517;
            if (loaded.listInt == null || loaded.listInt.Count != 3 || loaded.listInt[2] != 15) return 518;
            if (loaded.listStr == null || loaded.listStr.Count != 3 || loaded.listStr[2] != "omega") return 519;
            if (loaded.listObj == null || loaded.listObj.Count != 2 || loaded.listObj[1].kind != DamageKind.Plasma) return 520;
            return 0;
        }
    }
}
