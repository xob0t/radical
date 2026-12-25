using System;
using System.Collections.Generic;
using System.Text;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("json-utility")]
    public class JsonUtilityProbe : Probe
    {
        // Escape control chars / newlines so every logged JSON string stays on one diffable line.
        static string Esc(string s)
        {
            if (s == null) return "<null>";
            var sb = new StringBuilder(s.Length + 8);
            for (int i = 0; i < s.Length; i++)
            {
                char c = s[i];
                if (c == '\\') sb.Append("\\\\");
                else if (c == '\n') sb.Append("\\n");
                else if (c == '\r') sb.Append("\\r");
                else if (c == '\t') sb.Append("\\t");
                else if (c < 0x20 || c >= 0x7F) sb.Append("\\u").Append(((int)c).ToString("X4"));
                else sb.Append(c);
            }
            return sb.ToString();
        }

        static string HexChars(string s)
        {
            if (s == null) return "<null>";
            var sb = new StringBuilder();
            for (int i = 0; i < s.Length; i++)
            {
                if (i > 0) sb.Append(',');
                sb.Append(((int)s[i]).ToString("X4"));
            }
            return sb.ToString();
        }

        static void LogTry(string tag, Func<string> fn)
        {
            try
            {
                Conf.Line(tag + " OK " + fn());
            }
            catch (Exception e)
            {
                Conf.Line(tag + " EXC " + e.GetType().Name);
            }
        }

        // ---- Case 1: Primitives, floats, strings, chars, enums ----

        enum EnumInt { A = 0, B = -7, C = 42 }
        [Flags] enum EnumFlags { None = 0, Read = 1, Write = 2, Exec = 4 }
        enum EnumByte : byte { Zero = 0, High = 250 }
        enum EnumSByte : sbyte { Neg = -100, Pos = 100 }
        enum EnumShort : short { Neg = -12345, Pos = 12345 }
        enum EnumUShort : ushort { High = 60000 }
        enum EnumUInt : uint { High = 3000000000u }

        [Serializable]
        class PrimitivesBox
        {
            public bool bFalse;
            public bool bTrue;
            public sbyte i8;
            public byte u8;
            public short i16;
            public ushort u16;
            public int i32;
            public uint u32;
            public long i64;
            public ulong u64;
            public float f32;
            public double f64;
            public char chAscii;
            public char chZero;
            public char chUni;
            public string sNull;
            public string sEmpty;
            public string sEsc;
            public string sCtrl;
            public string sUni;
            public EnumInt eInt;
            public EnumFlags eFlags;
            public EnumByte eByte;
            public EnumSByte eSByte;
            public EnumShort eShort;
            public EnumUShort eUShort;
            public EnumUInt eUInt;
        }

        [Serializable]
        class FloatSingle { public float v; }

        [Serializable]
        class DoubleSingle { public double v; }

        [Serializable]
        class CharBox { public char c; }

        void RunPrimitives()
        {
            var src = new PrimitivesBox
            {
                bFalse = false,
                bTrue = true,
                i8 = -42,
                u8 = 250,
                i16 = -12345,
                u16 = 60000,
                i32 = -987654321,
                u32 = 3000000000u,
                i64 = -9007199254740993L,
                u64 = 18014398509481985UL,
                f32 = 3.25f,
                f64 = 2.718281828459045,
                chAscii = 'A',
                chZero = '\0',
                chUni = '\u3042',
                sNull = null,
                sEmpty = "",
                sEsc = "a\"b\\c/d\be\ff\ng\rh\ti",
                sCtrl = "\x00\x01\x1F\x7F",
                sUni = "\u00E9\u3042\uD83D\uDE00",
                eInt = EnumInt.B,
                eFlags = EnumFlags.Read | EnumFlags.Exec,
                eByte = EnumByte.High,
                eSByte = EnumSByte.Neg,
                eShort = EnumShort.Neg,
                eUShort = EnumUShort.High,
                eUInt = EnumUInt.High,
            };

            string json = JsonUtility.ToJson(src);
            Conf.Line("prim.json " + Esc(json));

            var dst = JsonUtility.FromJson<PrimitivesBox>(json);
            Conf.Begin("prim.rt1");
            Conf.Add("bf", Conf.B(dst.bFalse));
            Conf.Add("bt", Conf.B(dst.bTrue));
            Conf.Add("i8", dst.i8);
            Conf.Add("u8", dst.u8);
            Conf.Add("i16", dst.i16);
            Conf.Add("u16", dst.u16);
            Conf.Add("i32", dst.i32);
            Conf.Add("u32", dst.u32.ToString());
            Conf.Add("i64", dst.i64.ToString());
            Conf.Add("u64", dst.u64.ToString());
            Conf.Add("f32", Conf.F(dst.f32));
            Conf.Add("f64", Conf.D(dst.f64));
            Conf.End();

            Conf.Begin("prim.rt2");
            Conf.Add("chA", (int)dst.chAscii);
            Conf.Add("ch0", (int)dst.chZero);
            Conf.Add("chU", (int)dst.chUni);
            Conf.Add("sNullEqEmpty", Conf.B(dst.sNull == ""));
            Conf.Add("sEmptyEqEmpty", Conf.B(dst.sEmpty == ""));
            Conf.Add("sEscMatch", Conf.B(dst.sEsc == src.sEsc));
            Conf.Add("sCtrlHex", HexChars(dst.sCtrl));
            Conf.Add("sUniHex", HexChars(dst.sUni));
            Conf.End();

            Conf.Begin("prim.enums");
            Conf.Add("int", (int)dst.eInt);
            Conf.Add("flags", (int)dst.eFlags);
            Conf.Add("byte", (int)dst.eByte);
            Conf.Add("sbyte", (int)dst.eSByte);
            Conf.Add("short", (int)dst.eShort);
            Conf.Add("ushort", (int)dst.eUShort);
            Conf.Add("uint", ((uint)dst.eUInt).ToString());
            Conf.End();

            // Min/Max 64-bit integer limits
            var lim = new PrimitivesBox { i64 = long.MinValue, u64 = ulong.MaxValue };
            string limJson = JsonUtility.ToJson(lim);
            var limDst = JsonUtility.FromJson<PrimitivesBox>(limJson);
            Conf.Begin("prim.i64lim");
            Conf.Add("min", limDst.i64.ToString());
            Conf.Add("umax", limDst.u64.ToString());
            Conf.End();

            // Float formatting & special values
            float[] floats =
            {
                0f, -0f, 1f, -1f, 0.5f, 0.1f, 1.25f, 123456.789f, 1e-5f, 1e20f,
                float.MaxValue, float.MinValue, float.Epsilon,
                float.NaN, float.PositiveInfinity, float.NegativeInfinity
            };
            string[] fNames =
            {
                "zero", "negZero", "one", "negOne", "half", "tenth", "1.25", "123456.789", "1e-5", "1e20",
                "max", "min", "eps", "nan", "posInf", "negInf"
            };
            for (int i = 0; i < floats.Length; i++)
            {
                int idx = i;
                LogTry("float." + fNames[idx], () =>
                {
                    string fj = JsonUtility.ToJson(new FloatSingle { v = floats[idx] });
                    var fd = JsonUtility.FromJson<FloatSingle>(fj);
                    return Esc(fj) + " -> " + Conf.F(fd.v);
                });
            }

            // Double formatting & special values
            double[] doubles =
            {
                0d, -0d, 1d, 0.1d, 3.141592653589793, 1e-100, 1e100,
                double.MaxValue, double.MinValue, double.Epsilon,
                double.NaN, double.PositiveInfinity, double.NegativeInfinity
            };
            string[] dNames =
            {
                "zero", "negZero", "one", "tenth", "pi", "1e-100", "1e100",
                "max", "min", "eps", "nan", "posInf", "negInf"
            };
            for (int i = 0; i < doubles.Length; i++)
            {
                int idx = i;
                LogTry("double." + dNames[idx], () =>
                {
                    string dj = JsonUtility.ToJson(new DoubleSingle { v = doubles[idx] });
                    var dd = JsonUtility.FromJson<DoubleSingle>(dj);
                    return Esc(dj) + " -> " + Conf.D(dd.v);
                });
            }

            // Char deserialization edge cases
            string[] charJsons = { "{\"c\":65}", "{\"c\":\"A\"}", "{\"c\":\"\"}", "{\"c\":\"XYZ\"}", "{\"c\":null}" };
            string[] charNames = { "num65", "strA", "strEmpty", "strXYZ", "null" };
            for (int i = 0; i < charJsons.Length; i++)
            {
                int idx = i;
                LogTry("char." + charNames[idx], () =>
                {
                    var cb = new CharBox { c = 'Z' };
                    JsonUtility.FromJsonOverwrite(charJsons[idx], cb);
                    return ((int)cb.c).ToString();
                });
            }
        }

        // ---- Case 2: Visibility, attributes, modifiers, inheritance, top-level types ----

        class NonSerTopClass
        {
            public int pub = 1;
            [SerializeField] int privSer = 2;
            int priv = 3;
            protected int prot = 4;
            internal int intern = 5;
            [SerializeField] protected int protSer = 6;
            [SerializeField] internal int internSer = 7;
            [NonSerialized] public int pubNonSer = 8;
            [NonSerialized, SerializeField] public int bothPub = 9;
            [NonSerialized, SerializeField] int bothPriv = 10;
            public static int statField = 11;
            public readonly int roField = 12;
            public const int constField = 13;
            public int AutoProp { get; set; } = 14;
            [field: SerializeField] public int SerAutoProp { get; set; } = 15;
            public int TouchUnused() { return priv + prot + intern + bothPriv + privSer + protSer + internSer; }
        }

        struct NonSerTopStruct
        {
            public int a;
            [SerializeField] int b;
            int c;
            public NonSerTopStruct(int a, int b, int c) { this.a = a; this.b = b; this.c = c; }
            public int Sum() { return a + b + c; }
        }

        [Serializable]
        struct SerTopStruct
        {
            public int a;
            [SerializeField] int b;
            public SerTopStruct(int a, int b) { this.a = a; this.b = b; }
            public int GetB() { return b; }
        }

        [Serializable]
        class InheritBase
        {
            public int basePub = 10;
            [SerializeField] int basePrivSer = 20;
            [SerializeField] protected int baseProtSer = 30;
            public int shadow = 100;
            [SerializeField] int privShadow = 200;
            public int GetBasePriv() { return basePrivSer; }
            public int GetBaseProt() { return baseProtSer; }
            public int GetBasePrivShadow() { return privShadow; }
        }

        [Serializable]
        class InheritDerived : InheritBase
        {
            public int derivedPub = 40;
            [SerializeField] int derivedPrivSer = 50;
            public new int shadow = 101;
            [SerializeField] int privShadow = 201;
            public int GetDerivedPriv() { return derivedPrivSer; }
            public int GetDerivedPrivShadow() { return privShadow; }
        }

        class TestScriptableObject : ScriptableObject
        {
            public int soVal = 7;
            [SerializeField] string soName = "so";
            public string GetSoName() { return soName; }
        }

        class TestMonoBehaviour : MonoBehaviour
        {
            public int mbVal = 9;
            [SerializeField] string mbName = "mb";
            public string GetMbName() { return mbName; }
        }

        void RunVisibility()
        {
            var top = new NonSerTopClass();
            top.TouchUnused();
            string topJson = JsonUtility.ToJson(top);
            Conf.Line("vis.nonSerTopClass " + Esc(topJson));
            var topRt = JsonUtility.FromJson<NonSerTopClass>(topJson);
            Conf.Line("vis.nonSerTopClass.rt pub=" + topRt.pub + " serProp=" + topRt.SerAutoProp + " autoProp=" + topRt.AutoProp);

            var nsStruct = new NonSerTopStruct(11, 22, 33);
            nsStruct.Sum();
            LogTry("vis.nonSerTopStruct.to", () => Esc(JsonUtility.ToJson(nsStruct)));
            LogTry("vis.nonSerTopStruct.from", () =>
            {
                var r = JsonUtility.FromJson<NonSerTopStruct>("{\"a\":5,\"b\":6}");
                return "a=" + r.a + " sum=" + r.Sum();
            });

            var sStruct = new SerTopStruct(11, 22);
            LogTry("vis.serTopStruct.to", () => Esc(JsonUtility.ToJson(sStruct)));
            LogTry("vis.serTopStruct.from", () =>
            {
                var r = JsonUtility.FromJson<SerTopStruct>("{\"a\":5,\"b\":6}");
                return "a=" + r.a + " b=" + r.GetB();
            });

            // Inheritance & shadowing
            var der = new InheritDerived();
            string derJson = JsonUtility.ToJson(der);
            Conf.Line("vis.inherit.to " + Esc(derJson));
            var derRt = JsonUtility.FromJson<InheritDerived>(
                "{\"basePub\":1,\"basePrivSer\":2,\"baseProtSer\":3,\"derivedPub\":4,\"derivedPrivSer\":5,\"shadow\":99,\"privShadow\":88}");
            Conf.Begin("vis.inherit.from");
            Conf.Add("bp", derRt.basePub);
            Conf.Add("bpriv", derRt.GetBasePriv());
            Conf.Add("bprot", derRt.GetBaseProt());
            Conf.Add("dp", derRt.derivedPub);
            Conf.Add("dpriv", derRt.GetDerivedPriv());
            Conf.Add("bShad", ((InheritBase)derRt).shadow);
            Conf.Add("dShad", derRt.shadow);
            Conf.Add("bPShad", derRt.GetBasePrivShadow());
            Conf.Add("dPShad", derRt.GetDerivedPrivShadow());
            Conf.End();

            // ScriptableObject
            var so = ScriptableObject.CreateInstance<TestScriptableObject>();
            LogTry("vis.so.to", () => Esc(JsonUtility.ToJson(so)));
            LogTry("vis.so.ow", () =>
            {
                JsonUtility.FromJsonOverwrite("{\"soVal\":77,\"soName\":\"updated\"}", so);
                return so.soVal + "," + so.GetSoName();
            });
            LogTry("vis.so.from", () =>
            {
                var s2 = JsonUtility.FromJson<TestScriptableObject>("{\"soVal\":1}");
                return s2 == null ? "null" : "ok";
            });
            DestroyImmediate(so);

            // MonoBehaviour
            var go = new GameObject("JsonMBHost");
            var mb = go.AddComponent<TestMonoBehaviour>();
            LogTry("vis.mb.to", () => Esc(JsonUtility.ToJson(mb)));
            LogTry("vis.mb.ow", () =>
            {
                JsonUtility.FromJsonOverwrite("{\"mbVal\":88,\"mbName\":\"mb2\"}", mb);
                return mb.mbVal + "," + mb.GetMbName();
            });
            DestroyImmediate(go);
        }

        // ---- Case 3: Nested types, arrays, lists, polymorphism, depth limit, overwrite ----

        [Serializable]
        class SerChild
        {
            public int x = 1;
            public string s = "init";
        }

        [Serializable]
        class SerChildDerived : SerChild
        {
            public int extra = 99;
        }

        [Serializable]
        struct SerSubStruct
        {
            public int k;
            public string tag;
        }

        class PlainNonSerClass { public int x = 5; }
        struct PlainNonSerStruct { public int x; }

        [Serializable]
        class GenericBox<T>
        {
            public T val;
        }

        [Serializable]
        class NestedHost
        {
            public SerChild populated;
            public SerChild nullChild;
            public SerChild polyChild;
            public SerSubStruct subStruct;
            public PlainNonSerClass nonSerClass;
            public PlainNonSerStruct nonSerStruct;
            public GenericBox<int> genBox;
            public int[] intArr;
            public int[] nullArr;
            public int[] emptyArr;
            public string[] strArr;
            public SerChild[] objArr;
            public List<int> intList;
            public List<int> nullList;
            public List<int> emptyList;
            public List<string> strList;
            public List<SerSubStruct> structList;
            public List<SerChild> objList;
            public int[][] jagged;
            public List<List<int>> nestedList;
        }

        [Serializable]
        class RecNode
        {
            public int id;
            public RecNode next;
        }

        [Serializable]
        class RecListNode
        {
            public int id;
            public List<RecListNode> children;
        }

        [Serializable]
        class ChainL3 { public int v3 = 3; }
        [Serializable]
        class ChainL2 { public int v2 = 2; public ChainL3 l3; }
        [Serializable]
        class ChainL1 { public int v1 = 1; public ChainL2 l2; }

        [Serializable]
        class DefaultsHost
        {
            public int withInit = 7;
            public int noInit;
            public string strInit = "abc";
            public string strNoInit;
            public int[] arrNoInit;
            public int[] arrInit = new int[] { 1, 2 };
            public List<int> listNoInit;
            public List<int> listInit = new List<int> { 3, 4 };
            public SerChild childNoInit;
            public SerChild childInit = new SerChild { x = 5, s = "five" };
        }

        [Serializable]
        class NoDefaultCtor
        {
            public int a;
            public string b;
            public NoDefaultCtor(int a) { this.a = a; this.b = "ctor"; }
        }

        void RunNested()
        {
            var host = new NestedHost
            {
                populated = new SerChild { x = 10, s = "hi" },
                nullChild = null,
                polyChild = new SerChildDerived { x = 20, s = "poly", extra = 777 },
                subStruct = new SerSubStruct { k = 3, tag = "st" },
                nonSerClass = new PlainNonSerClass { x = 42 },
                nonSerStruct = new PlainNonSerStruct { x = 43 },
                genBox = new GenericBox<int> { val = 55 },
                intArr = new[] { 1, 2, 3 },
                nullArr = null,
                emptyArr = new int[0],
                strArr = new[] { "a", null, "" },
                objArr = new[] { new SerChild { x = 7, s = "seven" }, null },
                intList = new List<int> { 4, 5 },
                nullList = null,
                emptyList = new List<int>(),
                strList = new List<string> { "p", null },
                structList = new List<SerSubStruct> { new SerSubStruct { k = 8, tag = "sl" } },
                objList = new List<SerChild> { new SerChild { x = 9, s = "nine" }, null },
                jagged = new[] { new[] { 1 } },
                nestedList = new List<List<int>> { new List<int> { 2 } },
            };

            string json = JsonUtility.ToJson(host);
            Conf.Line("nested.to " + Esc(json));

            // Recursive depth limit check (both null chain and deep chain)
            var nullRec = new RecNode { id = 1, next = null };
            Conf.Line("nested.recNull " + Esc(JsonUtility.ToJson(nullRec)));

            RecNode head = new RecNode { id = 0 };
            RecNode cur = head;
            for (int i = 1; i <= 15; i++)
            {
                cur.next = new RecNode { id = i };
                cur = cur.next;
            }
            Conf.Line("nested.recDeep " + Esc(JsonUtility.ToJson(head)));

            // Non-cyclic nested chain (including null nested classes)
            Conf.Line("nested.chainNull " + Esc(JsonUtility.ToJson(new ChainL1())));

            // Recursive list depth limit
            RecListNode rRoot = new RecListNode { id = 0 };
            RecListNode rCur = rRoot;
            for (int i = 1; i <= 12; i++)
            {
                var next = new RecListNode { id = i };
                rCur.children = new List<RecListNode> { next };
                rCur = next;
            }
            Conf.Line("nested.recList " + Esc(JsonUtility.ToJson(rRoot)));

            // FromJson with "{}" (missing fields: defaults vs initializers)
            var def = JsonUtility.FromJson<DefaultsHost>("{}");
            Conf.Begin("nested.emptyObj");
            Conf.Add("wi", def.withInit);
            Conf.Add("ni", def.noInit);
            Conf.Add("si", Esc(def.strInit));
            Conf.Add("sni", Esc(def.strNoInit));
            Conf.Add("aniNull", Conf.B(def.arrNoInit == null));
            Conf.Add("aniLen", def.arrNoInit == null ? -1 : def.arrNoInit.Length);
            Conf.Add("aiLen", def.arrInit == null ? -1 : def.arrInit.Length);
            Conf.Add("lniNull", Conf.B(def.listNoInit == null));
            Conf.Add("lniCnt", def.listNoInit == null ? -1 : def.listNoInit.Count);
            Conf.Add("liCnt", def.listInit == null ? -1 : def.listInit.Count);
            Conf.Add("cniNull", Conf.B(def.childNoInit == null));
            Conf.Add("ciX", def.childInit == null ? -1 : def.childInit.x);
            Conf.End();

            // FromJson with explicit null values for string, array, list, child
            LogTry("nested.explicitNulls", () =>
            {
                var d = JsonUtility.FromJson<DefaultsHost>(
                    "{\"strInit\":null,\"arrInit\":null,\"listInit\":null,\"childInit\":null}");
                return "str=" + Esc(d.strInit) +
                       " arrNull=" + Conf.B(d.arrInit == null) +
                       " arrLen=" + (d.arrInit == null ? -1 : d.arrInit.Length) +
                       " listNull=" + Conf.B(d.listInit == null) +
                       " listCnt=" + (d.listInit == null ? -1 : d.listInit.Count) +
                       " childNull=" + Conf.B(d.childInit == null) +
                       " childX=" + (d.childInit == null ? -1 : d.childInit.x);
            });

            // FromJsonOverwrite: preserve untouched, resize/clear arrays & lists, identity checks, partial nested overwrite
            var ow = new DefaultsHost
            {
                withInit = 50,
                noInit = 60,
                strInit = "keep",
                arrInit = new[] { 10, 20, 30 },
                listInit = new List<int> { 100, 200, 300 },
                childInit = new SerChild { x = 11, s = "orig" }
            };
            var origListRef = ow.listInit;
            var origChildRef = ow.childInit;
            JsonUtility.FromJsonOverwrite(
                "{\"withInit\":99,\"arrInit\":[7],\"listInit\":[8,9],\"childInit\":{\"x\":22}}", ow);
            Conf.Begin("nested.ow1");
            Conf.Add("wi", ow.withInit);
            Conf.Add("ni", ow.noInit);
            Conf.Add("str", Esc(ow.strInit));
            Conf.Add("arr", ow.arrInit == null ? "null" : string.Join(",", ow.arrInit));
            Conf.Add("list", ow.listInit == null ? "null" : string.Join(",", ow.listInit));
            Conf.Add("sameList", Conf.B(ReferenceEquals(ow.listInit, origListRef)));
            Conf.Add("sameChild", Conf.B(ReferenceEquals(ow.childInit, origChildRef)));
            Conf.Add("cx", ow.childInit.x);
            Conf.Add("cs", Esc(ow.childInit.s));
            Conf.End();

            // FromJsonOverwrite clearing array & list to empty []
            JsonUtility.FromJsonOverwrite("{\"arrInit\":[],\"listInit\":[]}", ow);
            Conf.Begin("nested.owClear");
            Conf.Add("arrLen", ow.arrInit == null ? -1 : ow.arrInit.Length);
            Conf.Add("listCnt", ow.listInit == null ? -1 : ow.listInit.Count);
            Conf.End();

            // Class without parameterless constructor
            LogTry("nested.noDefaultCtor", () =>
            {
                var nd = JsonUtility.FromJson<NoDefaultCtor>("{\"a\":42,\"b\":\"ok\"}");
                return nd == null ? "null" : (nd.a + "," + Esc(nd.b));
            });
        }

        // ---- Case 4: Unity built-in value types & engine serializable types ----

        [Serializable]
        class BuiltinsCore
        {
            public Vector2 v2;
            public Vector3 v3;
            public Vector4 v4;
            public Vector2Int v2i;
            public Vector3Int v3i;
            public Quaternion q;
            public Color col;
            public Color32 col32;
            public Rect rect;
            public RectInt rectInt;
            public Bounds bounds;
            public BoundsInt boundsInt;
            public LayerMask mask;
            public Matrix4x4 mat;
            public RangeInt range;
            public Hash128 hash;
            public GameObject nullObj;
        }

        [Serializable]
        class CurveGradBox
        {
            public AnimationCurve curve;
            public Gradient grad;
        }

        void RunBuiltins()
        {
            var mat = new Matrix4x4();
            for (int r = 0; r < 4; r++)
                for (int c = 0; c < 4; c++)
                    mat[r, c] = r * 10 + c + 0.5f;

            var b = new BuiltinsCore
            {
                v2 = new Vector2(1.5f, -2.5f),
                v3 = new Vector3(1f, 2f, 3f),
                v4 = new Vector4(1f, 2f, 3f, 4f),
                v2i = new Vector2Int(-5, 6),
                v3i = new Vector3Int(7, -8, 9),
                q = new Quaternion(0.25f, 0.5f, -0.25f, 0.75f),
                col = new Color(0.25f, 0.5f, 0.75f, 1f),
                col32 = new Color32(10, 20, 30, 255),
                rect = new Rect(10f, 20f, 100f, 200f),
                rectInt = new RectInt(-1, -2, 30, 40),
                bounds = new Bounds(new Vector3(1f, 2f, 3f), new Vector3(4f, 6f, 8f)),
                boundsInt = new BoundsInt(new Vector3Int(1, 2, 3), new Vector3Int(4, 5, 6)),
                mask = new LayerMask { value = 0x15 },
                mat = mat,
                range = new RangeInt(5, 12),
                hash = new Hash128(0x01234567u, 0x89abcdefu, 0xfedcba98u, 0x76543210u),
                nullObj = null,
            };

            string bj = JsonUtility.ToJson(b);
            Conf.Line("builtins.to " + Esc(bj));

            var rt = JsonUtility.FromJson<BuiltinsCore>(bj);
            Conf.Begin("builtins.rt1");
            Conf.Add("v2", Conf.V(rt.v2));
            Conf.Add("v3", Conf.V(rt.v3));
            Conf.Add("v4", Conf.Q(new Quaternion(rt.v4.x, rt.v4.y, rt.v4.z, rt.v4.w)));
            Conf.Add("v2i", rt.v2i.x + "," + rt.v2i.y);
            Conf.Add("v3i", rt.v3i.x + "," + rt.v3i.y + "," + rt.v3i.z);
            Conf.Add("q", Conf.Q(rt.q));
            Conf.End();

            Conf.Begin("builtins.rt2");
            Conf.Add("col", Conf.Q(new Quaternion(rt.col.r, rt.col.g, rt.col.b, rt.col.a)));
            Conf.Add("col32", rt.col32.r + "," + rt.col32.g + "," + rt.col32.b + "," + rt.col32.a);
            Conf.Add("rect", Conf.Q(new Quaternion(rt.rect.x, rt.rect.y, rt.rect.width, rt.rect.height)));
            Conf.Add("ri", rt.rectInt.x + "," + rt.rectInt.y + "," + rt.rectInt.width + "," + rt.rectInt.height);
            Conf.Add("bc", Conf.V(rt.bounds.center));
            Conf.Add("be", Conf.V(rt.bounds.extents));
            Conf.Add("bi", rt.boundsInt.position.x + "," + rt.boundsInt.position.y + "," + rt.boundsInt.position.z +
                           "/" + rt.boundsInt.size.x + "," + rt.boundsInt.size.y + "," + rt.boundsInt.size.z);
            Conf.Add("mask", rt.mask.value);
            Conf.Add("m12", Conf.F(rt.mat[1, 2]));
            Conf.Add("m30", Conf.F(rt.mat[3, 0]));
            Conf.Add("range", rt.range.start + "," + rt.range.length);
            Conf.Add("hashEq", Conf.B(rt.hash == b.hash));
            Conf.Add("nullObj", Conf.B(rt.nullObj == null));
            Conf.End();

            // Top-level Unity built-in value types
            Conf.Line("builtins.topV3 " + Esc(JsonUtility.ToJson(new Vector3(1f, 2f, 3f))));
            var tv3 = JsonUtility.FromJson<Vector3>("{\"x\":4,\"y\":5,\"z\":6}");
            Conf.Line("builtins.topV3.rt " + Conf.V(tv3));
            Conf.Line("builtins.topCol32 " + Esc(JsonUtility.ToJson(new Color32(1, 2, 3, 4))));
            Conf.Line("builtins.topRect " + Esc(JsonUtility.ToJson(new Rect(1, 2, 3, 4))));

            // AnimationCurve & Gradient
            var curve = new AnimationCurve(new Keyframe(0f, 0f, 0f, 1f), new Keyframe(1f, 2f, 1f, 0f));
            curve.preWrapMode = WrapMode.PingPong;
            curve.postWrapMode = WrapMode.Loop;
            var grad = new Gradient();
            grad.SetKeys(
                new[] { new GradientColorKey(new Color(1f, 0f, 0f, 1f), 0f), new GradientColorKey(new Color(0f, 0f, 1f, 1f), 1f) },
                new[] { new GradientAlphaKey(0.25f, 0f), new GradientAlphaKey(0.75f, 1f) }
            );
            grad.mode = GradientMode.Fixed;
            var cg = new CurveGradBox { curve = curve, grad = grad };
            string cgj = JsonUtility.ToJson(cg);
            Conf.Line("builtins.curveGrad.to " + Esc(cgj));
            var cgRt = JsonUtility.FromJson<CurveGradBox>(cgj);
            Conf.Begin("builtins.curveGrad.rt");
            Conf.Add("cNull", Conf.B(cgRt.curve == null));
            Conf.Add("cLen", cgRt.curve == null ? -1 : cgRt.curve.length);
            Conf.Add("cPre", cgRt.curve == null ? -1 : (int)cgRt.curve.preWrapMode);
            Conf.Add("cPost", cgRt.curve == null ? -1 : (int)cgRt.curve.postWrapMode);
            Conf.Add("cEval", cgRt.curve == null ? "null" : Conf.F(cgRt.curve.Evaluate(0.5f)));
            Conf.Add("gNull", Conf.B(cgRt.grad == null));
            Conf.Add("gMode", cgRt.grad == null ? -1 : (int)cgRt.grad.mode);
            Conf.Add("gCk", cgRt.grad == null ? -1 : cgRt.grad.colorKeys.Length);
            Conf.Add("gAk", cgRt.grad == null ? -1 : cgRt.grad.alphaKeys.Length);
            Conf.Add("gEval", cgRt.grad == null ? "null" : Conf.Q(new Quaternion(
                cgRt.grad.Evaluate(0.5f).r, cgRt.grad.Evaluate(0.5f).g,
                cgRt.grad.Evaluate(0.5f).b, cgRt.grad.Evaluate(0.5f).a)));
            Conf.End();
        }

        // ---- Case 5: Edge cases, prettyPrint, errors, coercions, extra fields ----

        [Serializable]
        class EmptyObj { }

        [Serializable]
        class PrettyHost
        {
            public int a = 1;
            public string s = "hi";
            public EmptyObj emptyObj = new EmptyObj();
            public int[] emptyArr = new int[0];
            public int[] nums = new[] { 10, 20 };
            public SerChild[] objs = new[] { new SerChild { x = 2, s = "two" } };
        }

        [Serializable]
        class CoerceHost
        {
            public int i = 5;
            public byte b = 6;
            public bool flag = false;
            public float f = 1.5f;
            public double d = 2.5;
            public string s = "init";
        }

        interface IDummy { }
        abstract class DummyAbstract { public int x; }

        void RunEdges()
        {
            // Pretty printing
            Conf.Line("pretty.empty " + Esc(JsonUtility.ToJson(new EmptyObj(), true)));
            Conf.Line("pretty.full " + Esc(JsonUtility.ToJson(new PrettyHost(), true)));

            // Duplicate keys & unknown extra fields
            var dup = JsonUtility.FromJson<CoerceHost>(
                "{\"unknown1\":123,\"i\":10,\"unknownObj\":{\"a\":[1,true,null,\"x\"]},\"i\":20,\"unknownArr\":[[],{}],\"s\":\"\\u0041\\u3042\\uD83D\\uDE00\\/\\b\\f\"}");
            Conf.Begin("edge.dupExtra");
            Conf.Add("i", dup.i);
            Conf.Add("b", dup.b);
            Conf.Add("sHex", HexChars(dup.s));
            Conf.End();

            // Valid empty / null / object inputs
            string[] okInputs = { null, "", "{}", " { } " };
            string[] okNames = { "null", "empty", "emptyObj", "wsObj" };
            for (int i = 0; i < okInputs.Length; i++)
            {
                int idx = i;
                LogTry("from." + okNames[idx], () =>
                {
                    var r = JsonUtility.FromJson<CoerceHost>(okInputs[idx]);
                    return r == null ? "null" : ("i=" + r.i);
                });
                LogTry("ow." + okNames[idx], () =>
                {
                    var t = new CoerceHost { i = 77 };
                    JsonUtility.FromJsonOverwrite(okInputs[idx], t);
                    return "i=" + t.i;
                });
            }

            // Malformed JSON must throw and leave objectToOverwrite untouched
            var untouched = new CoerceHost { i = 77 };
            bool threwBad = false;
            try { JsonUtility.FromJsonOverwrite("{\"i\":999,}", untouched); }
            catch (Exception) { threwBad = true; }
            Conf.Line("ow.badUntouched threw=" + Conf.B(threwBad) + " i=" + untouched.i);

            // Type coercions & out-of-range numbers
            var coerceTests = new (string name, string json)[]
            {
                ("intFromFloatPos", "{\"i\":1.9}"),
                ("intFromFloatNeg", "{\"i\":-1.9}"),
                ("intFromSci", "{\"i\":1e2}"),
                ("intFromBoolTrue", "{\"i\":true}"),
                ("intFromBoolFalse", "{\"i\":false}"),
                ("intFromStr", "{\"i\":\"42\"}"),
                ("intFromNull", "{\"i\":null}"),
                ("intOverflow", "{\"i\":9999999999999999999}"),
                ("byteOverflow", "{\"b\":300}"),
                ("byteNeg", "{\"b\":-5}"),
                ("boolFrom1", "{\"flag\":1}"),
                ("boolFrom0", "{\"flag\":0}"),
                ("boolFrom2", "{\"flag\":2}"),
                ("boolFromStr", "{\"flag\":\"true\"}"),
                ("boolFromStrFalse", "{\"flag\":\"false\"}"),
                ("boolFromNull", "{\"flag\":null}"),
                ("floatFromInt", "{\"f\":42}"),
                ("floatFromBool", "{\"f\":true}"),
                ("floatFromStr", "{\"f\":\"2.25\"}"),
                ("floatFromNull", "{\"f\":null}"),
                ("floatFromNegZero", "{\"f\":-0.0}"),
                ("floatOverflow", "{\"f\":1e100}"),
                ("floatUnderflow", "{\"f\":1e-400}"),
                ("doubleFromInt", "{\"d\":42}"),
                ("doubleFromStr", "{\"d\":\"3.25\"}"),
                ("doubleFromNegZero", "{\"d\":-0.0}"),
                ("doubleUnderflow", "{\"d\":1e-400}"),
                ("strFromInt", "{\"s\":123}"),
                ("strFromBool", "{\"s\":true}"),
                ("strFromNull", "{\"s\":null}"),
                ("strFromObj", "{\"s\":{}}"),
                ("strFromArr", "{\"s\":[]}"),
            };
            foreach (var ct in coerceTests)
            {
                var ctest = ct;
                LogTry("coerce." + ctest.name, () =>
                {
                    var t = new CoerceHost { i = 5, b = 6, flag = false, f = 1.5f, d = 2.5, s = "init" };
                    JsonUtility.FromJsonOverwrite(ctest.json, t);
                    return "i=" + t.i + " b=" + t.b + " fl=" + Conf.B(t.flag) +
                           " f=" + Conf.F(t.f) + " d=" + Conf.D(t.d) + " s=" + Esc(t.s);
                });
            }

            // Top-level types for ToJson / FromJson / FromJsonOverwrite
            var go = new GameObject("JsonInvalidHost");
            LogTry("to.null", () => Esc(JsonUtility.ToJson(null)));
            LogTry("to.int", () => Esc(JsonUtility.ToJson(42)));
            LogTry("to.str", () => Esc(JsonUtility.ToJson("hello")));
            LogTry("to.arr", () => Esc(JsonUtility.ToJson(new[] { 1, 2 })));
            LogTry("to.list", () => Esc(JsonUtility.ToJson(new List<int> { 1, 2 })));
            LogTry("to.go", () => Esc(JsonUtility.ToJson(go)));

            LogTry("fromType.null", () => JsonUtility.FromJson("{}", null) == null ? "null" : "obj");
            LogTry("fromType.iface", () => JsonUtility.FromJson("{}", typeof(IDummy)) == null ? "null" : "obj");
            LogTry("fromType.abstract", () => JsonUtility.FromJson("{}", typeof(DummyAbstract)) == null ? "null" : "obj");
            LogTry("fromType.int", () => JsonUtility.FromJson("{}", typeof(int)).ToString());
            LogTry("fromType.str", () => Esc((string)JsonUtility.FromJson("{}", typeof(string))));
            LogTry("fromType.go", () => JsonUtility.FromJson("{}", typeof(GameObject)) == null ? "null" : "go");

            LogTry("owTarget.null", () => { JsonUtility.FromJsonOverwrite("{}", null); return "ok"; });
            LogTry("owTarget.go", () => { JsonUtility.FromJsonOverwrite("{}", go); return "ok"; });
            LogTry("owTarget.struct", () =>
            {
                object boxed = new SerTopStruct(1, 2);
                JsonUtility.FromJsonOverwrite("{\"a\":9,\"b\":8}", boxed);
                var s = (SerTopStruct)boxed;
                return s.a + "," + s.GetB();
            });
            DestroyImmediate(go);
        }

        void RunErrors()
        {
            // Exact exception type (ArgumentException) for native-side parse/type errors
            string[] badInputs =
            {
                "   \t\r\n ",
                "[1,2,3]",
                "123",
                "\"str\"",
                "true",
                "null",
                "{",
                "{\"i\":99,}",
                "{\"i\":99} extra",
                "{i:99}",
                "{\"s\":\"\\q\"}",
                "{\"s\":\"\\uD800\"}",
                "{\"s\":\"raw\nline\"}",
                "{\"d\":1e400}",
            };
            string[] badNames =
            {
                "ws", "arr", "num", "str", "bool", "jnull",
                "openBrace", "trailingComma", "trailingJunk", "unquotedKey",
                "badEsc", "loneSurr", "rawNewline", "doubleOverflow"
            };
            for (int i = 0; i < badInputs.Length; i++)
            {
                int idx = i;
                LogTry("from." + badNames[idx], () =>
                {
                    var r = JsonUtility.FromJson<CoerceHost>(badInputs[idx]);
                    return r == null ? "null" : ("i=" + r.i);
                });
                LogTry("ow." + badNames[idx], () =>
                {
                    var t = new CoerceHost { i = 77 };
                    JsonUtility.FromJsonOverwrite(badInputs[idx], t);
                    return "i=" + t.i;
                });
            }
            LogTry("fromType.arr", () => JsonUtility.FromJson("{}", typeof(int[])) == null ? "null" : "arr");
        }

        // ---- Case 6: ISerializationCallbackReceiver ----

        static readonly List<string> s_cbLog = new List<string>();

        [Serializable]
        class CbChild : ISerializationCallbackReceiver
        {
            public string tag;
            public int val;
            public void OnBeforeSerialize() { s_cbLog.Add("child.before:" + tag); val += 10; }
            public void OnAfterDeserialize() { s_cbLog.Add("child.after:" + tag); val += 1; }
        }

        [Serializable]
        struct CbStruct : ISerializationCallbackReceiver
        {
            public int v;
            public void OnBeforeSerialize() { s_cbLog.Add("struct.before:" + v); v += 100; }
            public void OnAfterDeserialize() { s_cbLog.Add("struct.after:" + v); v += 1; }
        }

        [Serializable]
        class CbParent : ISerializationCallbackReceiver
        {
            public int pVal;
            public CbChild child;
            public CbChild nullChild;
            public CbStruct st;
            public CbChild[] arr;
            public List<CbChild> list;

            public void OnBeforeSerialize() { s_cbLog.Add("parent.before"); pVal += 1000; }
            public void OnAfterDeserialize() { s_cbLog.Add("parent.after"); pVal += 1; }
        }

        [Serializable]
        class CbExplicit : ISerializationCallbackReceiver
        {
            public int v;
            void ISerializationCallbackReceiver.OnBeforeSerialize() { s_cbLog.Add("explicit.before"); v += 5; }
            void ISerializationCallbackReceiver.OnAfterDeserialize() { s_cbLog.Add("explicit.after"); v += 2; }
        }

        void RunCallbacks()
        {
            s_cbLog.Clear();
            var p = new CbParent
            {
                pVal = 1,
                child = new CbChild { tag = "c", val = 2 },
                nullChild = null,
                st = new CbStruct { v = 3 },
                arr = new[] { new CbChild { tag = "a0", val = 4 } },
                list = new List<CbChild> { new CbChild { tag = "l0", val = 5 } },
            };
            string pj = JsonUtility.ToJson(p);
            Conf.Line("cb.to.log " + string.Join(",", s_cbLog));
            Conf.Line("cb.to.json " + Esc(pj));

            s_cbLog.Clear();
            var pr = JsonUtility.FromJson<CbParent>(pj);
            Conf.Line("cb.from.log " + string.Join(",", s_cbLog));
            Conf.Line("cb.from.vals p=" + pr.pVal + " c=" + pr.child.val + " st=" + pr.st.v +
                      " a0=" + pr.arr[0].val + " l0=" + pr.list[0].val);

            s_cbLog.Clear();
            JsonUtility.FromJsonOverwrite(pj, pr);
            Conf.Line("cb.ow.log " + string.Join(",", s_cbLog));

            s_cbLog.Clear();
            var ex = new CbExplicit { v = 10 };
            string ej = JsonUtility.ToJson(ex);
            var er = JsonUtility.FromJson<CbExplicit>(ej);
            Conf.Line("cb.explicit.log " + string.Join(",", s_cbLog));
            Conf.Line("cb.explicit.vals json=" + Esc(ej) + " v=" + er.v);
        }

        protected override void Step()
        {
            if (Frame != 0) return;
            switch (Conf.Case)
            {
                case "primitives": RunPrimitives(); break;
                case "visibility": RunVisibility(); break;
                case "nested": RunNested(); break;
                case "builtins": RunBuiltins(); break;
                case "edges": RunEdges(); break;
                case "errors": RunErrors(); break;
                case "callbacks": RunCallbacks(); break;
                default: Conf.Line("ERROR unknown case " + Conf.Case); break;
            }
            Finish();
        }
    }
}
