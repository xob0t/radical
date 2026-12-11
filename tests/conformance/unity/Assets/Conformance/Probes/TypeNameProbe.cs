// Type.GetType on assembly-qualified engine type names. Data saved before Unity's module split (5.x and older) names
// the UnityEngine facade ("UnityEngine.GameObject, UnityEngine"), which Unity's player resolves through the facade's
// type forwarders; UnityEvent persistent calls resolve their Object argument type this way. Each line: the name and
// the resolved type's full name and assembly (or null). Each type named is one the program keeps: an AOT build drops
// the types nothing uses, and a name of one of those resolves to null whatever assembly it names.
using System;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("typename")]
    public class TypeNameProbe : Probe
    {
        static readonly string[] Names =
        {
            "UnityEngine.GameObject, UnityEngine",
            "UnityEngine.GameObject, UnityEngine.CoreModule",
            "UnityEngine.Transform, UnityEngine",
            "UnityEngine.Camera, UnityEngine",
            "UnityEngine.Rigidbody2D, UnityEngine",
            "UnityEngine.Animator, UnityEngine",
            "UnityEngine.Object, UnityEngine",
            "UnityEngine.NoSuchType, UnityEngine",
        };

        protected override void Step()
        {
            if (Frame != 0) return;
            foreach (string n in Names)
            {
                Type t = Type.GetType(n, false);
                Conf.Begin("type");
                Conf.Add("name", "\"" + n + "\"");
                Conf.Add("found", t == null ? "null" : t.FullName + "," + t.Assembly.GetName().Name);
                Conf.End();
            }
            Finish();
        }
    }
}
