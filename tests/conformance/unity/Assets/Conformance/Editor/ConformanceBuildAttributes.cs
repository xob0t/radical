// What a probe adds to the conformance build besides its root (ConformanceBuild.cs finds these by reflection, so a probe
// registers itself from its own files):
//   [ProbeSetup]      static void Setup(TheProbe probe): dresses the probe's root after the build added the probe to it
//                     (children, the assets it uses, its fields). The parameter's type says which probe.
//   [ConformanceScene] static string Make(): makes and saves a scene of its own, returns its path; the build adds it after
//                     the main scene. Probes load it by name.
//   [MainSceneSaved]  static void After(Scene scene, string path): runs once the main scene is saved (it may save it
//                     again).
using System;

namespace RadicalConformance
{
    [AttributeUsage(AttributeTargets.Method)]
    public sealed class ProbeSetupAttribute : Attribute { }

    [AttributeUsage(AttributeTargets.Method)]
    public sealed class ConformanceSceneAttribute : Attribute { }

    [AttributeUsage(AttributeTargets.Method)]
    public sealed class MainSceneSavedAttribute : Attribute { }
}
