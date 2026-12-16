using UnityEditor;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;
#if UNITY_6000_0_OR_NEWER
using Surface = UnityEngine.PhysicsMaterial;
using Mode = UnityEngine.PhysicsMaterialCombine;
#else
using Surface = UnityEngine.PhysicMaterial;
using Mode = UnityEngine.PhysicMaterialCombine;
#endif

namespace RadicalConformance
{
    static class ContactMaterialSetup
    {
        [ProbeSetup]
        static void Setup(ContactMaterialProbe probe)
        {
            Pair(probe, "average", Mode.Average, Mode.Average);
            Pair(probe, "minimum", Mode.Minimum, Mode.Average);
            Pair(probe, "multiply", Mode.Average, Mode.Multiply);
            Pair(probe, "maximum", Mode.Maximum, Mode.Multiply);
            Pair(probe, "priority", Mode.Multiply, Mode.Minimum);
            // Property setters can reject infinity. Exercise the serialized asset path instead.
            var grip = Pair(probe, "infinite", Mode.Maximum, Mode.Average);
            grip.bounciness = 0;
            grip.bounceCombine = Mode.Minimum;
            var data = new SerializedObject(grip);
#if UNITY_6000_0_OR_NEWER
            data.FindProperty("m_StaticFriction").floatValue = float.PositiveInfinity;
            data.FindProperty("m_DynamicFriction").floatValue = float.PositiveInfinity;
#else
            data.FindProperty("staticFriction").floatValue = float.PositiveInfinity;
            data.FindProperty("dynamicFriction").floatValue = float.PositiveInfinity;
#endif
            data.ApplyModifiedPropertiesWithoutUndo();
        }

        static Surface Material(string name, float value, Mode mode)
        {
            var m = new Surface(name) {
                bounciness = value, bounceCombine = mode,
                dynamicFriction = value, staticFriction = 0.95f, frictionCombine = mode
            };
            Save(m, "Contact-" + name + ".asset");
            return m;
        }

        static Surface Pair(ContactMaterialProbe probe, string id, Mode moving, Mode ground)
        {
            var origin = Vector3.forward * (2 * probe.transform.childCount);
            var sphere = Child(probe.transform, id);
            sphere.transform.localPosition = origin + Vector3.up * 0.58f;
            var surface = Material(id, 0.2f, moving);
            sphere.AddComponent<SphereCollider>().sharedMaterial = surface;
            sphere.AddComponent<Rigidbody>().freezeRotation = true;
            var floor = Child(probe.transform, id + "-floor");
            floor.transform.localPosition = origin + Vector3.down * 0.5f;
            var box = floor.AddComponent<BoxCollider>();
            box.size = new Vector3(8, 1, 2);
            box.sharedMaterial = Material(id + "-floor", 0.8f, ground);
            return surface;
        }
    }
}
