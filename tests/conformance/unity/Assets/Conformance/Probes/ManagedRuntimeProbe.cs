using System;
using System.Collections.Generic;
using System.Reflection;
using System.Runtime.InteropServices;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("integration-managed-runtime")]
    public class ManagedRuntimeProbe : Probe
    {
        [AttributeUsage(AttributeTargets.Class | AttributeTargets.Method)]
        sealed class TagAttr : Attribute
        {
            public readonly string Name;
            public readonly int Code;
            public TagAttr(string name, int code) { Name = name; Code = code; }
        }

        interface IScorable
        {
            int Add(int delta);
            int Value { get; }
        }

        struct CounterStruct : IScorable
        {
            public int Value { get; private set; }
            public CounterStruct(int v) { Value = v; }
            public int Add(int delta) { Value += delta; return Value; }
        }

        class BoxedPair<TKey, TVal>
        {
            public TKey Key;
            public TVal Val;
            public BoxedPair() { }
            public BoxedPair(TKey k, TVal v) { Key = k; Val = v; }
            public virtual string Describe<TExtra>(TExtra extra)
            {
                return Key + ":" + (Val == null ? "null" : Val.ToString()) + ":" + extra;
            }
        }

        [TagAttr("derived", 7)]
        sealed class FancyPair<TKey, TVal> : BoxedPair<TKey, TVal>
        {
            int m_secret = 41;
            public FancyPair() { }
            public FancyPair(TKey k, TVal v) : base(k, v) { }
            public override string Describe<TExtra>(TExtra extra)
            {
                return "fancy:" + base.Describe(extra) + ":" + m_secret;
            }
            [TagAttr("boom", 9)]
            public int Scale<T>(int x, T tag)
            {
                if (x < 0) throw new InvalidOperationException("neg:" + tag);
                return x * 3 + m_secret;
            }
        }

        sealed class RootPayload
        {
            public string Label;
            public int Checksum;
        }

        RootPayload m_fieldRoot;

        int InstanceAdder(int x) { return x + 10; }
        static int StaticAdder(int x) { return x + 100; }

        protected override void Step()
        {
            if (Frame != 0) return;

            // 1. Delegates, multicast combine/remove, open-instance delegate, closure capture.
            int sum = 0;
            int closed = 5;
            Action<int> a = v => sum += v + closed;
            Action<int> b = v => sum += v * 2;
            Action<int> multi = a + b;
            multi(3); // (3+5) + 6 = 14
            closed = 7;
            multi -= b;
            multi(4); // +(4+7) = 25
            var openFn = (Func<ManagedRuntimeProbe, int, int>)Delegate.CreateDelegate(
                typeof(Func<ManagedRuntimeProbe, int, int>),
                typeof(ManagedRuntimeProbe).GetMethod("InstanceAdder", BindingFlags.NonPublic | BindingFlags.Instance));
            Func<int, int> staticFn = StaticAdder;
            Conf.Line("delegates sum=" + sum + " open=" + openFn(this, 6) + " static=" + staticFn(6));

            // 2. Generics, generic virtual dispatch, variance, boxing & nullable.
            BoxedPair<int, string> p1 = new FancyPair<int, string>(4, "ok");
            var p2 = new BoxedPair<Vector2, int?>(new Vector2(1f, 2f), null);
            var p3 = new BoxedPair<Vector2, int?>(new Vector2(3f, 4f), 9);
            IEnumerable<object> cov = new List<string> { "alpha", "beta" };
            var covItems = new List<string>();
            foreach (object o in cov) covItems.Add((string)o);
            string contraOut = "";
            Action<object> objAct = o => contraOut = o.ToString();
            Action<string> strAct = objAct;
            strAct("gamma");

            var cs = new CounterStruct(10);
            IScorable boxed = cs;
            int b1 = boxed.Add(5);
            int b2 = boxed.Add(2);
            int? nEmpty = null, nVal = 12;
            object oEmpty = nEmpty, oVal = nVal;
            Conf.Begin("generics");
            Conf.Add("v1", p1.Describe(true));
            Conf.Add("v2", p2.Describe("x"));
            Conf.Add("v3", p3.Describe(5));
            Conf.Add("cov", string.Join(",", covItems.ToArray()));
            Conf.Add("contra", contraOut);
            Conf.Add("struct", cs.Value + "/" + b1 + "/" + b2 + "/" + ((CounterStruct)boxed).Value);
            Conf.Add("nullbox", Conf.B(oEmpty == null) + "," + ((int)oVal));
            Conf.End();

            // 3. Reflection, attributes, private field access, Activator, MakeGenericMethod, TargetInvocationException.
            // Keep AOT instantiations reachable for IL2CPP/dn2cpp.
            var aotSeed = new FancyPair<int, string>();
            int aotCheck = aotSeed.Scale(1, "aot");
            Type ft = typeof(FancyPair<int, string>);
            var clsAttr = (TagAttr)ft.GetCustomAttributes(typeof(TagAttr), false)[0];
            var inst = Activator.CreateInstance(ft);
            FieldInfo secret = ft.GetField("m_secret", BindingFlags.NonPublic | BindingFlags.Instance);
            int before = (int)secret.GetValue(inst);
            secret.SetValue(inst, 50);
            MethodInfo scale = ft.GetMethod("Scale").MakeGenericMethod(typeof(string));
            var mAttr = (TagAttr)ft.GetMethod("Scale").GetCustomAttributes(typeof(TagAttr), false)[0];
            int scaled = (int)scale.Invoke(inst, new object[] { 4, "ok" }) + (aotCheck - aotCheck);
            string tieMsg = "none";
            try
            {
                scale.Invoke(inst, new object[] { -1, "bad" });
            }
            catch (TargetInvocationException ex)
            {
                tieMsg = ex.InnerException.GetType().Name + ":" + ex.InnerException.Message;
            }
            Conf.Begin("reflection");
            Conf.Add("attr", clsAttr.Name + ":" + clsAttr.Code + "," + mAttr.Name + ":" + mAttr.Code);
            Conf.Add("assign", Conf.B(typeof(BoxedPair<int, string>).IsAssignableFrom(ft)) + "," +
                               Conf.B(typeof(IScorable).IsAssignableFrom(typeof(CounterStruct))));
            Conf.Add("secret", before + "->" + (int)secret.GetValue(inst));
            Conf.Add("scaled", scaled);
            Conf.Add("tie", tieMsg);
            Conf.End();

            // 4. Exceptions: try/catch/finally + rethrow.
            var trace = new List<string>();
            try
            {
                try
                {
                    trace.Add("try");
                    throw new ArgumentOutOfRangeException("idx");
                }
                catch (ArgumentException)
                {
                    trace.Add("rethrow");
                    throw;
                }
                finally
                {
                    trace.Add("inner_finally");
                }
            }
            catch (ArgumentOutOfRangeException e)
            {
                trace.Add("caught:" + e.ParamName);
            }
            finally
            {
                trace.Add("outer_finally");
            }
            Conf.Line("exceptions " + string.Join(">", trace.ToArray()));

            // 5. GC roots & UnityEngine.Object identity / fake-null semantics.
            m_fieldRoot = new RootPayload { Label = "field", Checksum = 1337 };
            var pinnedPayload = new RootPayload { Label = "handle", Checksum = 4242 };
            GCHandle handle = GCHandle.Alloc(pinnedPayload, GCHandleType.Normal);
            GC.Collect();
            GC.WaitForPendingFinalizers();
            var fromHandle = (RootPayload)handle.Target;
            handle.Free();

            var go = new GameObject("IdentityNode");
            var t1 = go.transform;
            var t2 = go.GetComponent<Transform>();
            bool sameBefore = (t1 == t2) && ReferenceEquals(t1, t2) && (go.GetInstanceID() != 0);
            DestroyImmediate(go);
            bool deadNull = (go == null) && !go && !ReferenceEquals(go, null);
            bool compNull = (t1 == null) && !ReferenceEquals(t1, null);
            Conf.Begin("roots");
            Conf.Add("field", m_fieldRoot.Label + ":" + m_fieldRoot.Checksum);
            Conf.Add("handle", fromHandle.Label + ":" + fromHandle.Checksum);
            Conf.Add("same", Conf.B(sameBefore));
            Conf.Add("dead", Conf.B(deadNull));
            Conf.Add("compDead", Conf.B(compNull));
            Conf.End();

            Finish();
        }
    }
}
