using System;
using System.Collections;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Serialization;
using System.Runtime.Serialization.Formatters.Binary;
using System.Text;
using System.Globalization;
using System.Threading;

// Global-namespace nested-vs-top-level shadowing fixtures for il2cpp_class_from_name().
// AAAOuter and AAAGenericOuter<T> sort alphabetically before ShadowTarget / GenericNestedTarget
// so their nested types appear earlier in image->classes and would shadow the top-level classes
// if nested types or closed generics entered Il2CppImage::class_index.
public class AAAOuter
{
    public class ShadowTarget
    {
        public static int NestedMarker() { return 111; }
    }

    public class OnlyNestedClass
    {
        public static int Marker() { return 222; }
    }
}

public class ShadowTarget
{
    public static int TopLevelMarker() { return 333; }
}

public class AAAGenericOuter<T>
{
    public class GenericNestedTarget
    {
        public T Value;
        public static int NestedMarker() { return 777; }
    }
}

public class GenericNestedTarget
{
    public static int TopLevelMarker() { return 888; }
}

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

namespace UnityEngine.Scripting
{
    [AttributeUsage(AttributeTargets.All, Inherited = false)]
    public sealed class PreserveAttribute : Attribute { }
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

    // Typeof-only generic definition (never statically closed) used to exercise runtime
    // template synthesis in Assembly.GetType while verifying illegal pointer/byref/void
    // generic arguments are rejected.
    public class TypeofOnlyMarker<T>
    {
        public int Tag;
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

    public class AAANsOuter
    {
        public class NsShadowTarget
        {
            public static int NestedMarker() { return 444; }
        }

        public class NsOnlyNestedClass
        {
            public static int Marker() { return 555; }
        }
    }

    public class NsShadowTarget
    {
        public static int TopLevelMarker() { return 666; }
    }

    public class GenericHolder<T>
    {
        public T Value;
    }

    // Pseudo-custom attribute fixtures (ECMA-335 II.21.2.1):
    // NonSerialized, Serializable, In, Out, Optional are encoded as metadata flags rather than PE CustomAttribute rows.
    [AttributeUsage(AttributeTargets.Field)]
    public sealed class ExtraFieldMarkerAttribute : Attribute { }

    public class PseudoAttrFieldHolder
    {
        // Only [NonSerialized] (no PE CustomAttribute rows, handles.Count == 0).
        [NonSerialized]
        public int OnlyNonSerialized;

        // Both [NonSerialized] and a real PE custom attribute.
        [NonSerialized]
        [ExtraFieldMarker]
        public string NonSerializedAndMarked;

        public int PlainField;
    }

    [Serializable]
    public class PseudoSerializableBase
    {
        public int BaseValue;
    }

    // Deliberately NOT [Serializable]: SerializableAttribute has Inherited = false.
    public class PseudoNonSerializableDerived : PseudoSerializableBase
    {
        public int DerivedValue;
    }

    [Serializable]
    public enum PseudoSerializableEnum
    {
        Zero = 0,
        One = 1,
    }

    public static class PseudoParamTarget
    {
        public static void Probe([In] int inOnly, [Out] int outOnly, [Optional] int optOnly,
            [In, Out, Optional] int combined, int plain)
        {
        }
    }

    // Open generic definition never statically closed: exercises CppEmitter.GenericDefinitionMembers.cs.
    [Serializable]
    public class PseudoGenericBox<T>
    {
        [NonSerialized]
        public T Hidden;
        public T Visible;

        public void Take([In] T a, [Out] T b, [Optional] T c) { }
    }

    // Re-entrant CompleteMembers vtable regression fixtures (takuma-komatsu/dn2cpp#1384).
    // Trigger A: generic Base<T> overriding ToString() + virtuals; DerivedA<T> and [Preserve] DerivedB<T>.
    public class ReentrantBase<T>
    {
        public override string ToString() { return "base:" + typeof(T).Name; }
        public virtual string Value() { return "base-val"; }
        public virtual string Extra() { return "base-extra"; }
    }

    public class ReentrantDerivedA<T> : ReentrantBase<T>
    {
        public override string Value() { return "derivedA-val"; }
        public override string Extra() { return "derivedA-extra"; }
    }

    [UnityEngine.Scripting.Preserve]
    public class ReentrantDerivedB<T> : ReentrantBase<T>
    {
        public override string Value() { return "derivedB-val"; }
        public override string Extra() { return "derivedB-extra"; }
    }

    // Trigger B: generic IfaceBase<T> : IReproOp<T> with an explicit interface implementation
    // (PopulateMethodImpls -> DecodeSignature -> CompletePendingSpecializations) + virtuals.
    public interface IReproOp<T>
    {
        T Run();
    }

    public abstract class IfaceBase<T> : IReproOp<T>
    {
        protected T _result;
        T IReproOp<T>.Run() { return _result; }
        public virtual string Execute(T input) { _result = input; return "iface-base-exec"; }
        public virtual string Destroy() { return "iface-base-destroy"; }
    }

    public class IfaceDerivedA<T> : IfaceBase<T>
    {
        public override string Execute(T input) { _result = input; return "iface-derivedA-exec"; }
        public override string Destroy() { return "iface-derivedA-destroy"; }
    }

    [UnityEngine.Scripting.Preserve]
    public class IfaceDerivedB<T> : IfaceBase<T>
    {
        public override string Execute(T input) { _result = input; return "iface-derivedB-exec"; }
        public override string Destroy() { return "iface-derivedB-destroy"; }
    }

    // Sibling BuildVtables TopologicalByBase fixture: non-generic leaf declared before its
    // non-generic ancestor with a closed generic middle class between them.
    public class TopoNonGenLeaf : TopoGenMid<int>
    {
        public override string Tag() { return "topo-leaf"; }
    }

    public class TopoGenMid<T> : TopoNonGenRoot
    {
        public override string Tag() { return "topo-mid"; }
    }

    public class TopoNonGenRoot
    {
        public virtual string Tag() { return "topo-root"; }
        public virtual int Code() { return 42; }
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

        // Deterministic Unity Mono/IL2CPP GetLegacyNonRandomizedHashCode regression probe:
        // verifies exact 32-bit DJB2-pair hashes over UTF-16 code units across empty, single,
        // even, odd, non-ASCII, virtual object dispatch, StringComparer.Ordinal, default
        // Dictionary<string, int>, and preserved OrdinalIgnoreCase behaviour.
        private static int ReferenceLegacyStringHash(string s)
        {
            uint h1 = 5381u;
            uint h2 = 5381u;
            for (int i = 0; i < s.Length; i += 2)
            {
                h1 = ((h1 << 5) + h1) ^ (ushort)s[i];
                if (i + 1 < s.Length)
                    h2 = ((h2 << 5) + h2) ^ (ushort)s[i + 1];
            }
            return unchecked((int)(h1 + (h2 * 1566083941u)));
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static int HashOfString(string s) { return s.GetHashCode(); }

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static int HashOfObject(object o) { return o.GetHashCode(); }

        public static int StringHashCodeProbe()
        {
            // Addressables 2.x ContentCatalogData.kMagic == "ContentCatalogData".GetHashCode().
            const int kCatalogMagic = 0x0DE38942;
            if ("ContentCatalogData".GetHashCode() != kCatalogMagic) return 1;
            string dynCatalog = new string("ContentCatalogData".ToCharArray());
            if (dynCatalog.GetHashCode() != kCatalogMagic) return 2;
            if (HashOfObject((object)"ContentCatalogData") != kCatalogMagic) return 3;
            if (HashOfObject((object)dynCatalog) != kCatalogMagic) return 4;

            // Empty, single-char, even, odd, and non-ASCII UTF-16 (including high 0xFFFF unit).
            string[] samples = new[]
            {
                "",
                "A",
                "ab",
                "abc",
                "abcd",
                "\u00E9\u3042",
                "\u00E9\u3042\uFFFF",
                "ContentCatalogData",
            };
            int[] expected = new[]
            {
                0x162A16FE,
                0x162CB7DD,
                0x412F7A47,
                0x418632AA,
                unchecked((int)0x9CCE0216),
                0x521DF66F,
                0x5274E256,
                kCatalogMagic,
            };

            for (int i = 0; i < samples.Length; i++)
            {
                string s = samples[i];
                int want = expected[i];
                if (ReferenceLegacyStringHash(s) != want) return 10 + i;
                if (s.GetHashCode() != want) return 20 + i;
                if (HashOfString(s) != want) return 30 + i;
                if (HashOfObject((object)s) != want) return 40 + i;
                string copy = new string(s.ToCharArray());
                if (copy.GetHashCode() != want) return 50 + i;
                if (HashOfObject((object)copy) != want) return 60 + i;
                if (StringComparer.Ordinal.GetHashCode(copy) != want) return 70 + i;
                if (StringComparer.Ordinal.GetHashCode((object)copy) != want) return 80 + i;
                if (EqualityComparer<string>.Default.GetHashCode(copy) != want) return 90 + i;
            }

            if (EqualityComparer<string>.Default.GetHashCode(null) != 0) return 100;

            // Dictionary<string, int> with default comparer and explicit StringComparer.Ordinal.
            var dictDefault = new Dictionary<string, int>();
            var dictOrdinal = new Dictionary<string, int>(StringComparer.Ordinal);
            for (int i = 0; i < samples.Length; i++)
            {
                dictDefault[samples[i]] = 100 + i;
                dictOrdinal[samples[i]] = 200 + i;
            }
            for (int i = 0; i < samples.Length; i++)
            {
                string probe = new string(samples[i].ToCharArray());
                int v1, v2;
                if (!dictDefault.TryGetValue(probe, out v1) || v1 != 100 + i) return 110 + i;
                if (!dictOrdinal.TryGetValue(probe, out v2) || v2 != 200 + i) return 120 + i;
            }
            if (dictDefault.ContainsKey("contentcatalogdata")) return 130;
            if (dictOrdinal.ContainsKey("contentcatalogdata")) return 131;

            // OrdinalIgnoreCase remains self-consistent with EqualsIgnoreCase.
            var dictOic = new Dictionary<string, int>(StringComparer.OrdinalIgnoreCase);
            dictOic["ContentCatalogData"] = 77;
            int vOic;
            if (!dictOic.TryGetValue("contentcatalogdata", out vOic) || vOic != 77) return 140;
            if (!dictOic.TryGetValue("CONTENTCATALOGDATA", out vOic) || vOic != 77) return 141;
            if (StringComparer.OrdinalIgnoreCase.GetHashCode("ContentCatalogData") !=
                StringComparer.OrdinalIgnoreCase.GetHashCode("contentcatalogdata")) return 142;

            return 0;
        }

        // Assembly.GetType / Assembly.CreateInstance / Activator.CreateInstance(asm, type)
        // type-forwarder and strict assembly-scoping regression probe.
        public static int AssemblyGetTypeForwardersProbe()
        {
            Assembly mscorlib = Assembly.Load("mscorlib");
            Assembly self = typeof(GameBehaviour).Assembly;
            if (mscorlib == null || self == null) return 1;

            // Retain nested generic definition & closed generic used by the lookup assertions.
            Type listOpen = typeof(List<>);
            Type listStr = typeof(List<string>);
            Type listEnum = typeof(List<>.Enumerator);
            Type strArr = typeof(string[]);
            Type intPtr = typeof(int).MakePointerType();
            Type strByRef = typeof(string).MakeByRefType();

            // 1. Forwarded primitive / reference types out of facade mscorlib.
            if (mscorlib.GetType("System.String") != typeof(string)) return 10;
            if (mscorlib.GetType("System.String", false) != typeof(string)) return 11;
            if (mscorlib.GetType("System.String", true) != typeof(string)) return 12;
            if (mscorlib.GetType("system.string", false, true) != typeof(string)) return 13;
            if (mscorlib.GetType("system.string", true, true) != typeof(string)) return 14;
            if (mscorlib.GetType("system.string", false, false) != null) return 15;
            if (mscorlib.GetType("System.Int32") != typeof(int)) return 16;
            if (mscorlib.GetType("system.int32", true, true) != typeof(int)) return 17;

            // 2. Forwarded open generic, nested type of forwarded outer type, array, pointer, byref, closed generic.
            if (mscorlib.GetType("System.Collections.Generic.List`1") != listOpen) return 20;
            if (mscorlib.GetType("system.collections.generic.list`1", false, true) != listOpen) return 21;
            if (mscorlib.GetType("System.Collections.Generic.List`1+Enumerator") != listEnum) return 22;
            if (mscorlib.GetType("system.collections.generic.list`1+enumerator", false, true) != listEnum) return 23;
            if (mscorlib.GetType("System.String[]") != strArr) return 24;
            if (mscorlib.GetType("system.string[]", false, true) != strArr) return 25;
            if (mscorlib.GetType("System.Int32*") != intPtr) return 26;
            if (mscorlib.GetType("System.String&") != strByRef) return 27;
            if (mscorlib.GetType("System.Int32&&") != null) return 28;
            if (mscorlib.GetType("System.Int32&[]") != null) return 29;
            if (mscorlib.GetType("System.Int32&*") != null) return 120;
            if (mscorlib.GetType("System.Void[]") != null) return 121;
            if (mscorlib.GetType("System.Int32[*]") != null) return 122;
            if (mscorlib.GetType("System.Int32[,]") != typeof(int[,])) return 123;
            if (mscorlib.GetType("System.Int32*[]") != intPtr.MakeArrayType()) return 124;
            if (mscorlib.GetType("System.Collections.Generic.List`1[[System.String, mscorlib]]") != listStr) return 30;
            if (mscorlib.GetType("System.Collections.Generic.List`1[System.String]") != listStr) return 31;
            if (mscorlib.GetType("System.Collections.Generic.List`1[System.Int32*]") != null) return 32;
            if (mscorlib.GetType("System.Collections.Generic.List`1[System.Int32&]") != null) return 33;
            if (mscorlib.GetType("System.Collections.Generic.List`1[System.Void]") != null) return 34;

            // Runtime-template typeof-only generic: valid argument synthesizes and round-trips,
            // while pointer, byref, and Void arguments must be rejected rather than synthesized.
            Type markerOpen = typeof(TypeofOnlyMarker<>);
            Type markerStr = markerOpen.MakeGenericType(typeof(string));
            if (markerStr == null || self.GetType("RadicalBridgeTest.TypeofOnlyMarker`1[[System.String, mscorlib]]") != markerStr) return 35;
            if (self.GetType("RadicalBridgeTest.TypeofOnlyMarker`1[[System.Int32*, mscorlib]]") != null) return 36;
            if (self.GetType("RadicalBridgeTest.TypeofOnlyMarker`1[[System.Int32&, mscorlib]]") != null) return 37;
            if (self.GetType("RadicalBridgeTest.TypeofOnlyMarker`1[[System.Void, mscorlib]]") != null) return 38;

            // 3. Assembly.CreateInstance and Activator.CreateInstance(asmName, typeName) through facade mscorlib.
            // Touch Activator.CreateInstance(typeof(MemoryStream), object[]) so --trim-reflection retains
            // MemoryStream..ctor() for args-based reflection activation.
            if (!(Activator.CreateInstance(typeof(MemoryStream), new object[0]) is MemoryStream)) return 39;
            object msObj1 = mscorlib.CreateInstance("System.IO.MemoryStream");
            if (msObj1 == null || msObj1.GetType() != typeof(MemoryStream)) return 40;
            object msObj2 = mscorlib.CreateInstance("system.io.memorystream", true);
            if (msObj2 == null || msObj2.GetType() != typeof(MemoryStream)) return 41;
            object intObj = mscorlib.CreateInstance("System.Int32");
            if (!(intObj is int) || (int)intObj != 0) return 42;
            var handle = Activator.CreateInstance("mscorlib", "System.IO.MemoryStream");
            object unwrapped = handle != null ? handle.Unwrap() : null;
            if (unwrapped == null || unwrapped.GetType() != typeof(MemoryStream)) return 43;
            var intHandle = Activator.CreateInstance("mscorlib", "System.Int32");
            object unwrappedInt = intHandle != null ? intHandle.Unwrap() : null;
            if (!(unwrappedInt is int) || (int)unwrappedInt != 0) return 44;

            // 4. Local types in receiver assembly still resolve normally.
            if (self.GetType("RadicalBridgeTest.GameBehaviour") != typeof(GameBehaviour)) return 50;
            if (self.GetType("radicalbridgetest.gamebehaviour", false, true) != typeof(GameBehaviour)) return 51;
            if (self.GetType("RadicalBridgeTest.FullSavePayload+NestedEntry") != typeof(FullSavePayload.NestedEntry)) return 52;

            // 5. Strict assembly scoping: non-facade assembly MUST NOT leak CoreLib types.
            if (self.GetType("System.String") != null) return 60;
            if (self.GetType("System.String[]") != null) return 61;
            if (self.GetType("System.Int32*") != null) return 62;
            if (self.GetType("System.String&") != null) return 63;
            if (self.GetType("System.Collections.Generic.List`1") != null) return 64;
            if (self.GetType("System.Collections.Generic.List`1[[System.String, mscorlib]]") != null) return 65;
            if (self.CreateInstance("System.Object") != null) return 66;
            if (mscorlib.GetType("RadicalBridgeTest.GameBehaviour") != null) return 67;

            // 6. Cross-assembly / top-level assembly qualifiers MUST NOT escape receiver assembly.
            if (self.GetType("System.String, System.Private.CoreLib") != null) return 70;
            if (self.GetType("System.String, mscorlib") != null) return 71;
            if (mscorlib.GetType("RadicalBridgeTest.GameBehaviour, UnityBridgeTest") != null) return 72;
            if (mscorlib.GetType("System.String, mscorlib") != null) return 73;
            if (self.GetType("RadicalBridgeTest.GameBehaviour, UnityBridgeTest") != null) return 74;
            if (self.CreateInstance("System.String, mscorlib") != null) return 75;

            // 7. throwOnError: true throws TypeLoadException on missing/unscoped types and
            // ArgumentException on top-level assembly qualifiers (matching .NET).
            bool threw = false;
            try { self.GetType("System.String", true); }
            catch (TypeLoadException) { threw = true; }
            if (!threw) return 80;

            threw = false;
            try { mscorlib.GetType("RadicalBridgeTest.GameBehaviour", true); }
            catch (TypeLoadException) { threw = true; }
            if (!threw) return 81;

            threw = false;
            try { self.GetType("System.String, System.Private.CoreLib", true); }
            catch (ArgumentException) { threw = true; }
            if (!threw) return 82;

            threw = false;
            try { mscorlib.GetType("RadicalBridgeTest.GameBehaviour, UnityBridgeTest", true); }
            catch (ArgumentException) { threw = true; }
            if (!threw) return 83;

            threw = false;
            try { Activator.CreateInstance("UnityBridgeTest", "System.String, mscorlib"); }
            catch (ArgumentException) { threw = true; }
            if (!threw) return 84;

            return 0;
        }

        // Re-entrant CompleteMembers vtable regression probe (triggers both BuildVtableForSpecialization
        // and PopulateMethodImpls paths while a [Preserve] derived specialization is queued).
        private static int VerifyReentrantBase<T>(string expectedTypeName, int codeBase)
        {
            Type tA = typeof(ReentrantDerivedA<T>);
            Type tB = typeof(ReentrantDerivedB<T>);
            ReentrantBase<T> a = new ReentrantDerivedA<T>();
            if (tA == null || tB == null || a == null) return codeBase + 1;
            if (a.Value() != "derivedA-val") return codeBase + 2;
            if (a.Extra() != "derivedA-extra") return codeBase + 3;
            if (a.ToString() != "base:" + expectedTypeName) return codeBase + 4;

            ReentrantBase<T> b = (ReentrantBase<T>)Activator.CreateInstance(tB);
            if (b == null) return codeBase + 5;
            if (b.Value() != "derivedB-val") return codeBase + 6;
            if (b.Extra() != "derivedB-extra") return codeBase + 7;
            if (b.ToString() != "base:" + expectedTypeName) return codeBase + 8;
            if (b.GetHashCode() != b.GetHashCode()) return codeBase + 9;
            return 0;
        }

        private static int VerifyReentrantIface<T>(T sampleA, T sampleB, int codeBase)
        {
            Type tA = typeof(IfaceDerivedA<T>);
            Type tB = typeof(IfaceDerivedB<T>);
            IfaceBase<T> a = new IfaceDerivedA<T>();
            if (tA == null || tB == null || a == null) return codeBase + 1;
            if (a.Execute(sampleA) != "iface-derivedA-exec") return codeBase + 2;
            if (a.Destroy() != "iface-derivedA-destroy") return codeBase + 3;
            if (!EqualityComparer<T>.Default.Equals(((IReproOp<T>)a).Run(), sampleA)) return codeBase + 4;

            IfaceBase<T> b = (IfaceBase<T>)Activator.CreateInstance(tB);
            if (b == null) return codeBase + 5;
            if (b.Execute(sampleB) != "iface-derivedB-exec") return codeBase + 6;
            if (b.Destroy() != "iface-derivedB-destroy") return codeBase + 7;
            if (!EqualityComparer<T>.Default.Equals(((IReproOp<T>)b).Run(), sampleB)) return codeBase + 8;
            string s = b.ToString();
            if (string.IsNullOrEmpty(s)) return codeBase + 9;
            if (b.GetHashCode() != b.GetHashCode()) return codeBase + 10;
            return 0;
        }

        public static int ReentrantVtableProbe()
        {
            int rc = VerifyReentrantBase<int>("Int32", 10);
            if (rc != 0) return rc;
            rc = VerifyReentrantBase<string>("String", 30);
            if (rc != 0) return rc;
            rc = VerifyReentrantIface<int>(123, 456, 50);
            if (rc != 0) return rc;
            rc = VerifyReentrantIface<string>("alpha", "beta", 70);
            if (rc != 0) return rc;

            TopoNonGenRoot topo = new TopoNonGenLeaf();
            if (topo.Tag() != "topo-leaf") return 90;
            if (topo.Code() != 42) return 91;
            return 0;
        }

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

        // Keeps nested-vs-top-level shadowing and closed-generic fixtures reachable in image->classes.
        public static int TouchClassFromNameTargets()
        {
            var a1 = new AAAOuter();
            var a2 = new AAAOuter.ShadowTarget();
            var a3 = new AAAOuter.OnlyNestedClass();
            var a4 = new ShadowTarget();
            var g1 = new AAAGenericOuter<int>.GenericNestedTarget { Value = 1 };
            var g2 = new GenericNestedTarget();
            var n1 = new AAANsOuter();
            var n2 = new AAANsOuter.NsShadowTarget();
            var n3 = new AAANsOuter.NsOnlyNestedClass();
            var n4 = new NsShadowTarget();
            var h1 = new GenericHolder<int> { Value = 10 };
            var h2 = new GenericHolder<string> { Value = "hi" };
            if (a1 == null || a2 == null || a3 == null || a4 == null ||
                g1 == null || g2 == null || n1 == null || n2 == null ||
                n3 == null || n4 == null || h1 == null || h2 == null)
                return -1;
            return AAAOuter.ShadowTarget.NestedMarker() +
                   AAAOuter.OnlyNestedClass.Marker() +
                   ShadowTarget.TopLevelMarker() +
                   AAAGenericOuter<int>.GenericNestedTarget.NestedMarker() +
                   GenericNestedTarget.TopLevelMarker() +
                   AAANsOuter.NsShadowTarget.NestedMarker() +
                   AAANsOuter.NsOnlyNestedClass.Marker() +
                   NsShadowTarget.TopLevelMarker() +
                   g1.Value + h1.Value + h2.Value.Length;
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

        // Dynamic/opaque reflection helper (mirrors Newtonsoft.Json's ReflectionUtils.GetAttributes)
        // where the static analyzer cannot prove the concrete FieldInfo owner.
        [MethodImpl(MethodImplOptions.NoInlining)]
        private static object[] DynamicGetAttrs(object instance, string fieldName, Type attrType)
        {
            FieldInfo f = instance.GetType().GetField(fieldName, BindingFlags.Public | BindingFlags.Instance);
            return attrType == null ? f.GetCustomAttributes(false) : f.GetCustomAttributes(attrType, false);
        }

        private static bool HasAttrData(IList<CustomAttributeData> list, Type attrType)
        {
            if (list == null) return false;
            for (int i = 0; i < list.Count; i++)
                if (list[i].AttributeType == attrType)
                    return true;
            return false;
        }

        private static bool ContainsAttrInstance(object[] attrs, Type attrType)
        {
            if (attrs == null) return false;
            for (int i = 0; i < attrs.Length; i++)
                if (attrs[i] != null && attrs[i].GetType() == attrType)
                    return true;
            return false;
        }

        public static int PseudoCustomAttributesProbe()
        {
            // 1. [NonSerialized] on a field with NO other custom attributes (handles.Count == 0).
            FieldInfo fOnly = typeof(PseudoAttrFieldHolder).GetField("OnlyNonSerialized");
            if (fOnly == null) return 1;
            if (!fOnly.IsNotSerialized) return 2;
            if (!fOnly.IsDefined(typeof(NonSerializedAttribute), false)) return 3;
            object[] onlyTyped = fOnly.GetCustomAttributes(typeof(NonSerializedAttribute), false);
            if (onlyTyped == null || onlyTyped.Length != 1 || !(onlyTyped is NonSerializedAttribute[]) || !(onlyTyped[0] is NonSerializedAttribute)) return 4;
            object[] onlyAll = fOnly.GetCustomAttributes(false);
            if (onlyAll == null || onlyAll.Length != 1 || !ContainsAttrInstance(onlyAll, typeof(NonSerializedAttribute))) return 5;
            if (!Attribute.IsDefined(fOnly, typeof(NonSerializedAttribute))) return 6;
            if (!(Attribute.GetCustomAttribute(fOnly, typeof(NonSerializedAttribute)) is NonSerializedAttribute)) return 7;
            if (!HasAttrData(fOnly.GetCustomAttributesData(), typeof(NonSerializedAttribute))) return 8;

            // 2. [NonSerialized] combined with a real PE custom attribute ([ExtraFieldMarker]).
            FieldInfo fBoth = typeof(PseudoAttrFieldHolder).GetField("NonSerializedAndMarked");
            if (fBoth == null) return 10;
            if (!fBoth.IsNotSerialized) return 11;
            if (!fBoth.IsDefined(typeof(NonSerializedAttribute), false)) return 12;
            if (!fBoth.IsDefined(typeof(ExtraFieldMarkerAttribute), false)) return 13;
            object[] bothTyped = fBoth.GetCustomAttributes(typeof(NonSerializedAttribute), false);
            if (bothTyped == null || bothTyped.Length != 1 || !(bothTyped is NonSerializedAttribute[])) return 14;
            object[] bothAll = fBoth.GetCustomAttributes(false);
            if (bothAll == null || bothAll.Length != 2
                || !ContainsAttrInstance(bothAll, typeof(NonSerializedAttribute))
                || !ContainsAttrInstance(bothAll, typeof(ExtraFieldMarkerAttribute))) return 15;
            if (!Attribute.IsDefined(fBoth, typeof(NonSerializedAttribute))) return 16;
            if (!(Attribute.GetCustomAttribute(fBoth, typeof(NonSerializedAttribute)) is NonSerializedAttribute)) return 17;
            IList<CustomAttributeData> bothData = fBoth.GetCustomAttributesData();
            if (!HasAttrData(bothData, typeof(NonSerializedAttribute))
                || !HasAttrData(bothData, typeof(ExtraFieldMarkerAttribute))) return 18;

            // 3. Normal field without [NonSerialized] must return false / empty / null.
            FieldInfo fPlain = typeof(PseudoAttrFieldHolder).GetField("PlainField");
            if (fPlain == null) return 20;
            if (fPlain.IsNotSerialized) return 21;
            if (fPlain.IsDefined(typeof(NonSerializedAttribute), false)) return 22;
            if (fPlain.GetCustomAttributes(typeof(NonSerializedAttribute), false).Length != 0) return 23;
            if (fPlain.GetCustomAttributes(false).Length != 0) return 24;
            if (Attribute.IsDefined(fPlain, typeof(NonSerializedAttribute))) return 25;
            if (Attribute.GetCustomAttribute(fPlain, typeof(NonSerializedAttribute)) != null) return 26;
            if (HasAttrData(fPlain.GetCustomAttributesData(), typeof(NonSerializedAttribute))) return 27;

            // 3b. Dynamic/unknown-owner reflection path (like Newtonsoft.Json).
            object holderObj = new PseudoAttrFieldHolder();
            object[] dynTyped = DynamicGetAttrs(holderObj, "OnlyNonSerialized", typeof(NonSerializedAttribute));
            if (dynTyped == null || dynTyped.Length != 1 || !(dynTyped[0] is NonSerializedAttribute)) return 28;
            object[] dynAll = DynamicGetAttrs(holderObj, "OnlyNonSerialized", null);
            if (dynAll == null || !ContainsAttrInstance(dynAll, typeof(NonSerializedAttribute))) return 29;

            // 4. [Serializable] type + non-serializable derived class (Inherited = false!).
            Type baseT = typeof(PseudoSerializableBase);
            Type derivedT = typeof(PseudoNonSerializableDerived);
            if (!baseT.IsDefined(typeof(SerializableAttribute), false)) return 30;
            object[] baseSer = baseT.GetCustomAttributes(typeof(SerializableAttribute), false);
            if (baseSer == null || baseSer.Length != 1 || !(baseSer is SerializableAttribute[]) || !(baseSer[0] is SerializableAttribute)) return 31;
            if (!ContainsAttrInstance(baseT.GetCustomAttributes(false), typeof(SerializableAttribute))) return 32;
            if (!Attribute.IsDefined(baseT, typeof(SerializableAttribute), false)) return 33;
            if (!(Attribute.GetCustomAttribute(baseT, typeof(SerializableAttribute), false) is SerializableAttribute)) return 34;
            if (!HasAttrData(baseT.GetCustomAttributesData(), typeof(SerializableAttribute))) return 35;

            if (derivedT.IsDefined(typeof(SerializableAttribute), false)) return 36;
            if (derivedT.IsDefined(typeof(SerializableAttribute), true)) return 37;
            if (derivedT.GetCustomAttributes(typeof(SerializableAttribute), true).Length != 0) return 38;
            if (Attribute.IsDefined(derivedT, typeof(SerializableAttribute), true)) return 39;
            if (Attribute.GetCustomAttribute(derivedT, typeof(SerializableAttribute), true) != null) return 40;
            if (HasAttrData(derivedT.GetCustomAttributesData(), typeof(SerializableAttribute))) return 41;

            // [Serializable] struct and [Serializable] enum both carry TypeAttributes.Serializable (0x2000).
            if (!typeof(PointStruct).IsDefined(typeof(SerializableAttribute), false)) return 42;
            if (typeof(PointStruct).GetCustomAttributes(typeof(SerializableAttribute), false).Length != 1) return 43;
            if (!typeof(PseudoSerializableEnum).IsDefined(typeof(SerializableAttribute), false)) return 44;
            if (typeof(PseudoSerializableEnum).GetCustomAttributes(typeof(SerializableAttribute), false).Length != 1) return 45;
            if (!HasAttrData(typeof(PseudoSerializableEnum).GetCustomAttributesData(), typeof(SerializableAttribute))) return 46;

            // 5. [In], [Out], [Optional] parameters on a method.
            MethodInfo pm = typeof(PseudoParamTarget).GetMethod("Probe");
            if (pm == null) return 50;
            ParameterInfo[] ps = pm.GetParameters();
            if (ps == null || ps.Length != 5) return 51;

            // ps[0]: [In]
            if (!ps[0].IsDefined(typeof(InAttribute), false) || ps[0].IsDefined(typeof(OutAttribute), false) || ps[0].IsDefined(typeof(OptionalAttribute), false)) return 52;
            object[] p0Attrs = ps[0].GetCustomAttributes(typeof(InAttribute), false);
            if (p0Attrs == null || p0Attrs.Length != 1 || !(p0Attrs is InAttribute[]) || !(p0Attrs[0] is InAttribute)) return 53;
            if (!ContainsAttrInstance(ps[0].GetCustomAttributes(false), typeof(InAttribute))) return 54;
            if (!HasAttrData(ps[0].GetCustomAttributesData(), typeof(InAttribute))) return 55;

            // ps[1]: [Out]
            if (ps[1].IsDefined(typeof(InAttribute), false) || !ps[1].IsDefined(typeof(OutAttribute), false) || ps[1].IsDefined(typeof(OptionalAttribute), false)) return 56;
            object[] p1Attrs = ps[1].GetCustomAttributes(typeof(OutAttribute), false);
            if (p1Attrs == null || p1Attrs.Length != 1 || !(p1Attrs is OutAttribute[]) || !(p1Attrs[0] is OutAttribute)) return 57;
            if (!HasAttrData(ps[1].GetCustomAttributesData(), typeof(OutAttribute))) return 58;

            // ps[2]: [Optional]
            if (ps[2].IsDefined(typeof(InAttribute), false) || ps[2].IsDefined(typeof(OutAttribute), false) || !ps[2].IsDefined(typeof(OptionalAttribute), false)) return 59;
            object[] p2Attrs = ps[2].GetCustomAttributes(typeof(OptionalAttribute), false);
            if (p2Attrs == null || p2Attrs.Length != 1 || !(p2Attrs is OptionalAttribute[]) || !(p2Attrs[0] is OptionalAttribute)) return 60;
            if (!HasAttrData(ps[2].GetCustomAttributesData(), typeof(OptionalAttribute))) return 61;

            // ps[3]: [In, Out, Optional]
            if (!ps[3].IsDefined(typeof(InAttribute), false) || !ps[3].IsDefined(typeof(OutAttribute), false) || !ps[3].IsDefined(typeof(OptionalAttribute), false)) return 62;
            object[] p3All = ps[3].GetCustomAttributes(false);
            if (p3All == null || p3All.Length != 3
                || !ContainsAttrInstance(p3All, typeof(InAttribute))
                || !ContainsAttrInstance(p3All, typeof(OutAttribute))
                || !ContainsAttrInstance(p3All, typeof(OptionalAttribute))) return 63;
            IList<CustomAttributeData> p3Data = ps[3].GetCustomAttributesData();
            if (!HasAttrData(p3Data, typeof(InAttribute))
                || !HasAttrData(p3Data, typeof(OutAttribute))
                || !HasAttrData(p3Data, typeof(OptionalAttribute))) return 64;

            // ps[4]: plain
            if (ps[4].IsDefined(typeof(InAttribute), false) || ps[4].IsDefined(typeof(OutAttribute), false) || ps[4].IsDefined(typeof(OptionalAttribute), false)) return 65;
            if (ps[4].GetCustomAttributes(false).Length != 0) return 66;

            // 6. Open generic type definition (typeof(PseudoGenericBox<>)) with [Serializable], [NonSerialized] field, and [In]/[Out]/[Optional] params.
            Type openGen = typeof(PseudoGenericBox<>);
            if (!openGen.IsDefined(typeof(SerializableAttribute), false)) return 70;
            object[] ogSer = openGen.GetCustomAttributes(typeof(SerializableAttribute), false);
            if (ogSer == null || ogSer.Length != 1 || !(ogSer[0] is SerializableAttribute)) return 71;
            if (!HasAttrData(openGen.GetCustomAttributesData(), typeof(SerializableAttribute))) return 72;

            FieldInfo ogHidden = openGen.GetField("Hidden");
            FieldInfo ogVisible = openGen.GetField("Visible");
            if (ogHidden == null || ogVisible == null) return 73;
            if (!ogHidden.IsNotSerialized) return 74;
            if (!ogHidden.IsDefined(typeof(NonSerializedAttribute), false)) return 75;
            object[] ogHidAttrs = ogHidden.GetCustomAttributes(typeof(NonSerializedAttribute), false);
            if (ogHidAttrs == null || ogHidAttrs.Length != 1 || !(ogHidAttrs[0] is NonSerializedAttribute)) return 76;
            if (!HasAttrData(ogHidden.GetCustomAttributesData(), typeof(NonSerializedAttribute))) return 77;
            if (ogVisible.IsNotSerialized || ogVisible.IsDefined(typeof(NonSerializedAttribute), false)) return 78;

            MethodInfo ogTake = openGen.GetMethod("Take");
            if (ogTake == null) return 79;
            ParameterInfo[] ogParams = ogTake.GetParameters();
            if (ogParams == null || ogParams.Length != 3) return 80;
            if (!ogParams[0].IsDefined(typeof(InAttribute), false) || ogParams[0].GetCustomAttributes(typeof(InAttribute), false).Length != 1) return 81;
            if (!ogParams[1].IsDefined(typeof(OutAttribute), false) || ogParams[1].GetCustomAttributes(typeof(OutAttribute), false).Length != 1) return 82;
            if (!ogParams[2].IsDefined(typeof(OptionalAttribute), false) || ogParams[2].GetCustomAttributes(typeof(OptionalAttribute), false).Length != 1) return 83;

            // 7. Generic CustomAttributeExtensions.GetCustomAttribute<T>() / GetCustomAttributes<T>() over pseudo-attributes.
            if (fOnly.GetCustomAttribute<NonSerializedAttribute>() == null) return 90;
            if (fOnly.GetCustomAttributes<NonSerializedAttribute>().Count() != 1) return 91;
            if (fPlain.GetCustomAttribute<NonSerializedAttribute>() != null) return 92;
            if (fPlain.GetCustomAttributes<NonSerializedAttribute>().Count() != 0) return 93;
            if (baseT.GetCustomAttribute<SerializableAttribute>() == null) return 94;
            if (derivedT.GetCustomAttribute<SerializableAttribute>(true) != null) return 95;
            if (ps[0].GetCustomAttribute<InAttribute>() == null) return 96;
            if (ps[1].GetCustomAttribute<OutAttribute>() == null) return 97;
            if (ps[2].GetCustomAttribute<OptionalAttribute>() == null) return 98;

            return 0;
        }

        // Regression probe for lazy reflection indexes:
        //   - dn2cpp_assembly_get_types (CSR assembly-to-types index)
        //   - dn2cpp_memberinfo_declaring_type (nested-to-declaring index)
        //   - dn2cpp_type_registry_find_nested (handle-to-index lookup)
        // Invoked BEFORE other reflection probes in host_test so the worker threads
        // below race on the cold first-call initialization of all three indexes.
        public static int ReflectionIndexProbe()
        {
            // Keep generic outer/nested closed instantiations reachable alongside open defs.
            var keep1 = new IndexOuter.IndexMid.IndexInner { Marker = 1 };
            var keep2 = new IndexGenericOuter<int>.Inner.Deep { Value = 2 };
            var keep3 = new IndexGenericOuter<string>.Inner.Deep { Value = "s" };
            var keep4 = new IndexGenericOuter<int>.GenericInner<string> { First = 3, Second = "t" };
            if (keep1.Marker + keep2.Value + keep3.Value.Length + keep4.First + keep4.Second.Length <= 0)
                return 1;

            // 1. Multi-threaded first-call race across all lazy reflection indexes.
            const int threadCount = 6;
            var go = new ManualResetEvent(false);
            int ready = 0;
            int[] threadErrors = new int[threadCount];
            Type[][] threadSelfTypes = new Type[threadCount][];
            Thread[] threads = new Thread[threadCount];

            for (int t = 0; t < threadCount; t++)
            {
                int slot = t;
                threads[t] = new Thread(() =>
                {
                    Interlocked.Increment(ref ready);
                    go.WaitOne();
                    try
                    {
                        Assembly selfAsm = typeof(GameBehaviour).Assembly;
                        Assembly coreAsm = typeof(int).Assembly;
                        Assembly facadeAsm = Assembly.Load("mscorlib");

                        Type[] selfTypes = selfAsm.GetTypes();
                        Type[] coreTypes = coreAsm.GetTypes();
                        Type[] facadeTypes = facadeAsm.GetTypes();

                        if (selfTypes == null || selfTypes.Length == 0) { threadErrors[slot] = 101; return; }
                        if (coreTypes == null || coreTypes.Length == 0) { threadErrors[slot] = 102; return; }
                        if (facadeTypes == null || facadeTypes.Length != 0) { threadErrors[slot] = 103; return; }

                        if (typeof(IndexOuter.IndexMid.IndexInner).DeclaringType != typeof(IndexOuter.IndexMid))
                        { threadErrors[slot] = 104; return; }
                        if (typeof(IndexGenericOuter<int>.Inner).DeclaringType != typeof(IndexGenericOuter<>))
                        { threadErrors[slot] = 105; return; }
                        if (Type.GetType("RadicalBridgeTest.IndexOuter+IndexMid+IndexInner") != typeof(IndexOuter.IndexMid.IndexInner))
                        { threadErrors[slot] = 106; return; }

                        threadSelfTypes[slot] = selfTypes;
                    }
                    catch
                    {
                        threadErrors[slot] = 199;
                    }
                });
                threads[t].Start();
            }

            while (Volatile.Read(ref ready) < threadCount)
                Thread.Yield();
            go.Set();
            for (int t = 0; t < threadCount; t++)
                threads[t].Join();
            go.Close();

            for (int t = 0; t < threadCount; t++)
            {
                if (threadErrors[t] != 0) return threadErrors[t];
                if (threadSelfTypes[t] == null || threadSelfTypes[t].Length != threadSelfTypes[0].Length)
                    return 110;
                for (int i = 0; i < threadSelfTypes[0].Length; i++)
                    if (threadSelfTypes[t][i] != threadSelfTypes[0][i])
                        return 111;
            }

            // 2. Assembly.GetTypes() exact membership, <Module> exclusion, and isolation across assemblies.
            Assembly core = typeof(int).Assembly;
            Assembly self = typeof(GameBehaviour).Assembly;
            Assembly mscorlib = Assembly.Load("mscorlib");
            Assembly covAsm = null;
            Assembly[] loaded = AppDomain.CurrentDomain.GetAssemblies();
            if (loaded == null || loaded.Length < 2) return 10;
            for (int i = 0; i < loaded.Length; i++)
            {
                if (loaded[i] != null && loaded[i].GetName().Name == "CovariantOverride")
                {
                    covAsm = loaded[i];
                    break;
                }
            }
            if (covAsm == null) return 11;

            Type[] coreList = core.GetTypes();
            Type[] selfList = self.GetTypes();
            Type[] covList = covAsm.GetTypes();
            Type[] mscorlibList = mscorlib.GetTypes();

            if (mscorlibList == null || mscorlibList.Length != 0) return 12;

            // CoreLib checks: includes core primitives/System.Object, excludes user types and <Module>.
            if (Array.IndexOf(coreList, typeof(int)) < 0) return 13;
            if (Array.IndexOf(coreList, typeof(string)) < 0) return 14;
            if (Array.IndexOf(coreList, typeof(object)) < 0) return 15;
            if (Array.IndexOf(coreList, typeof(GameBehaviour)) >= 0) return 16;
            for (int i = 0; i < coreList.Length; i++)
                if (coreList[i] == null || coreList[i].Name == "<Module>" || coreList[i].FullName == "<Module>")
                    return 17;

            // User assembly checks: includes top-level, nested, and generic nested types, excludes CoreLib and <Module>.
            if (Array.IndexOf(selfList, typeof(GameBehaviour)) < 0) return 20;
            if (Array.IndexOf(selfList, typeof(IndexOuter)) < 0) return 21;
            if (Array.IndexOf(selfList, typeof(IndexOuter.IndexMid)) < 0) return 22;
            if (Array.IndexOf(selfList, typeof(IndexOuter.IndexMid.IndexInner)) < 0) return 23;
            if (Array.IndexOf(selfList, typeof(IndexGenericOuter<>)) < 0) return 24;
            if (Array.IndexOf(selfList, typeof(IndexGenericOuter<>.Inner)) < 0) return 25;
            if (Array.IndexOf(selfList, typeof(IndexGenericOuter<>.Inner.Deep)) < 0) return 26;
            if (Array.IndexOf(selfList, typeof(IndexGenericOuter<>.GenericInner<>)) < 0) return 27;
            if (Array.IndexOf(selfList, typeof(int)) >= 0) return 28;
            for (int i = 0; i < selfList.Length; i++)
                if (selfList[i] == null || selfList[i].Name == "<Module>" || selfList[i].FullName == "<Module>")
                    return 29;

            // Secondary assembly with [ModuleInitializer] (real <Module> in registry): excludes <Module>, has CovProbe.
            bool foundCovProbe = false;
            bool foundCovDogLeaf = false;
            for (int i = 0; i < covList.Length; i++)
            {
                Type ct = covList[i];
                if (ct == null || ct.Name == "<Module>" || ct.FullName == "<Module>") return 30;
                if (ct == typeof(GameBehaviour) || ct == typeof(int)) return 31;
                if (ct.Name == "CovProbe") foundCovProbe = true;
                if (ct.Name == "CovDogLeaf") foundCovDogLeaf = true;
            }
            if (!foundCovProbe || !foundCovDogLeaf) return 32;

            // Repeated calls across all loaded assemblies: distinct array instances, identical deterministic order.
            Type[][] baseline = new Type[loaded.Length][];
            for (int a = 0; a < loaded.Length; a++)
            {
                baseline[a] = loaded[a].GetTypes();
                if (baseline[a] == null) return 35;
                for (int i = 0; i < baseline[a].Length; i++)
                    if (baseline[a][i] == null || baseline[a][i].Name == "<Module>")
                        return 36;
            }
            for (int pass = 0; pass < 20; pass++)
            {
                for (int a = 0; a < loaded.Length; a++)
                {
                    Type[] again = loaded[a].GetTypes();
                    if (again == null || object.ReferenceEquals(again, baseline[a])) return 37;
                    if (again.Length != baseline[a].Length) return 38;
                    for (int i = 0; i < again.Length; i++)
                        if (again[i] != baseline[a][i])
                            return 39;
                }
            }

            // 3. Type.DeclaringType: non-nested, single-level, multi-level, and open/closed generic nested types.
            if (typeof(GameBehaviour).DeclaringType != null) return 40;
            if (typeof(IndexOuter).DeclaringType != null) return 41;
            if (typeof(IndexGenericOuter<>).DeclaringType != null) return 42;
            if (typeof(IndexGenericOuter<int>).DeclaringType != null) return 43;
            if (typeof(int).DeclaringType != null) return 44;

            if (typeof(IndexOuter.IndexMid).DeclaringType != typeof(IndexOuter)) return 45;
            Type midFromInner = typeof(IndexOuter.IndexMid.IndexInner).DeclaringType;
            if (midFromInner != typeof(IndexOuter.IndexMid)) return 46;
            if (midFromInner.DeclaringType != typeof(IndexOuter)) return 47;
            if (midFromInner.DeclaringType.DeclaringType != null) return 48;

            if (typeof(IndexGenericOuter<>.Inner).DeclaringType != typeof(IndexGenericOuter<>)) return 50;
            if (typeof(IndexGenericOuter<int>.Inner).DeclaringType != typeof(IndexGenericOuter<>)) return 51;
            if (typeof(IndexGenericOuter<string>.Inner).DeclaringType != typeof(IndexGenericOuter<>)) return 52;
            if (typeof(IndexGenericOuter<>.Inner.Deep).DeclaringType != typeof(IndexGenericOuter<>.Inner)) return 53;
            if (typeof(IndexGenericOuter<int>.Inner.Deep).DeclaringType != typeof(IndexGenericOuter<>.Inner)) return 54;
            if (typeof(IndexGenericOuter<>.GenericInner<>).DeclaringType != typeof(IndexGenericOuter<>)) return 55;
            if (typeof(IndexGenericOuter<int>.GenericInner<string>).DeclaringType != typeof(IndexGenericOuter<>)) return 56;

            // 4. Nested type resolution (dn2cpp_type_registry_find_nested) over single/multi-level & case-insensitive names.
            if (Type.GetType("RadicalBridgeTest.IndexOuter+IndexMid") != typeof(IndexOuter.IndexMid)) return 60;
            if (Type.GetType("RadicalBridgeTest.IndexOuter+IndexMid+IndexInner") != typeof(IndexOuter.IndexMid.IndexInner)) return 61;
            if (Type.GetType("radicalbridgetest.indexouter+indexmid+indexinner", false, true) != typeof(IndexOuter.IndexMid.IndexInner)) return 62;
            if (Type.GetType("RadicalBridgeTest.IndexOuter+NoSuchNested") != null) return 63;
            if (self.GetType("RadicalBridgeTest.IndexOuter+IndexMid+IndexInner") != typeof(IndexOuter.IndexMid.IndexInner)) return 64;

            // 5. Compact sorted forwarder lookup (mscorlib -> System.Private.CoreLib) + miss + case-insensitive.
            if (Type.GetType("System.Int32, mscorlib") != typeof(int)) return 70;
            if (Type.GetType("System.Collections.Generic.List`1, mscorlib") != typeof(List<>)) return 71;
            if (Type.GetType("system.int32, mscorlib", false, true) != typeof(int)) return 72;
            if (Type.GetType("System.NoSuchForwardedType, mscorlib") != null) return 73;

            // 6. Open-addressed String.Intern / String.IsInterned: empty string, miss/hit identity,
            //    rehash past initial capacity (64 -> 512), and GC survival under incremental barriers.
            string emptyDyn = new string(new char[0]);
            string emptyInterned = string.Intern(emptyDyn);
            if (!object.ReferenceEquals(string.IsInterned(""), emptyInterned)) return 80;
            if (!object.ReferenceEquals(string.Intern(new string(new char[0])), emptyInterned)) return 81;

            const int internCount = 320;
            string[] sampleRefs = new string[16];
            for (int i = 0; i < internCount; i++)
            {
                char[] chars = ("compact_intern_" + i.ToString()).ToCharArray();
                string fresh = new string(chars);
                if (string.IsInterned(fresh) != null) return 82;
                string pinned = string.Intern(fresh);
                if (!object.ReferenceEquals(pinned, fresh)) return 83;
                if (i < sampleRefs.Length) sampleRefs[i] = pinned;
            }
            GC.Collect();
            GC.WaitForPendingFinalizers();
            GC.Collect();
            for (int i = 0; i < internCount; i++)
            {
                char[] chars = ("compact_intern_" + i.ToString()).ToCharArray();
                string copy = new string(chars);
                string found = string.IsInterned(copy);
                if (found == null) return 84;
                if (!object.ReferenceEquals(string.Intern(copy), found)) return 85;
                if (i < sampleRefs.Length && !object.ReferenceEquals(found, sampleRefs[i])) return 86;
            }

            return 0;
        }
    }

    public class IndexOuter
    {
        public class IndexMid
        {
            public class IndexInner
            {
                public int Marker;
            }
        }
    }

    public class IndexGenericOuter<T>
    {
        public class Inner
        {
            public class Deep
            {
                public T Value;
            }
        }

        public class GenericInner<U>
        {
            public T First;
            public U Second;
        }
    }
}
