// GameObject.FindGameObjectsWithTag: returns active scene objects with the tag,
// non-null empty array when none match, and tracks activation changes.
using System;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("find-tag-all")]
    public class FindTagAllProbe : Probe
    {
        public override int Frames { get { return 2; } }

        static void LogTag(string label, string tag)
        {
            GameObject[] objs = GameObject.FindGameObjectsWithTag(tag);
            string[] names = new string[objs.Length];
            for (int i = 0; i < objs.Length; ++i) names[i] = objs[i].name;
            Array.Sort(names, StringComparer.Ordinal);
            Conf.Begin("tag");
            Conf.Add("label", label);
            Conf.Add("nonNull", Conf.B(objs != null));
            Conf.Add("count", objs.Length);
            Conf.Add("names", string.Join(",", names));
            Conf.End();
        }

        protected override void Step()
        {
            LogTag("empty", "Finish");

            var a = new GameObject("Alpha");
            a.tag = "Respawn";
            var b = new GameObject("Beta");
            b.tag = "Respawn";
            var c = new GameObject("Gamma");
            c.tag = "Respawn";
            c.SetActive(false);

            LogTag("two-active", "Respawn");

            a.SetActive(false);
            c.SetActive(true);
            LogTag("toggled", "Respawn");

            b.tag = "Untagged";
            LogTag("retagged", "Respawn");

            Destroy(a);
            Destroy(b);
            Destroy(c);
            Finish();
        }
    }
}
