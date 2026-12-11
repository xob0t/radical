// Declares a probe. The conformance build (Editor/ConformanceBuild.cs) finds every class carrying it and puts it on its
// own root, Probes/<name>, in the scene; the runs in tests/conformance/cases/<id>.json name the probe by that name.
using System;

namespace RadicalConformance
{
    [AttributeUsage(AttributeTargets.Class, Inherited = false)]
    public sealed class ConformanceProbeAttribute : Attribute
    {
        public readonly string Name;

        public ConformanceProbeAttribute(string name)
        {
            Name = name;
        }
    }
}
