using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class MaterialFrictionSetup
    {
        static PhysicMaterial MakeMat(string file, float stat, float dyn, float bounce)
        {
            var mat = new PhysicMaterial
            {
                staticFriction = stat,
                dynamicFriction = dyn,
                bounciness = bounce,
                frictionCombine = PhysicMaterialCombine.Average,
                bounceCombine = PhysicMaterialCombine.Average
            };
            Save(mat, file);
            return mat;
        }

        static void MakeLane(Transform parent, string name, float x, PhysicMaterial mat)
        {
            var pad = Child(parent, "Floor_" + name);
            pad.transform.position = new Vector3(x, -0.5f, 0f);
            var fc = pad.AddComponent<BoxCollider>();
            fc.size = new Vector3(2.5f, 1f, 6f);
            fc.sharedMaterial = mat;

            // Dynamic sliding test: tilted 15 deg around Z, given horizontal velocity so mu=0.4 slips while mu=2.0 grips.
            var box = Child(parent, "Box_" + name);
            box.transform.position = new Vector3(x, 0.155f, 0f);
            box.transform.rotation = Quaternion.Euler(0f, 0f, 15f);
            var bc = box.AddComponent<BoxCollider>();
            bc.size = new Vector3(0.116f, 0.290f, 0.116f);
            bc.sharedMaterial = mat;
            var rb = box.AddComponent<Rigidbody>();
            rb.mass = 1f;
            rb.drag = 0f;
            rb.angularDrag = 0.05f;
            rb.useGravity = true;

            // Static breakaway test: flat box on same pad pushed from rest with 10 N (3.92 N < 10 N < 19.62 N).
            var flat = Child(parent, "Flat_" + name);
            flat.transform.position = new Vector3(x, 0.058f, 2f);
            var fbc = flat.AddComponent<BoxCollider>();
            fbc.size = new Vector3(0.290f, 0.116f, 0.290f);
            fbc.sharedMaterial = mat;
            var frb = flat.AddComponent<Rigidbody>();
            frb.mass = 1f;
            frb.drag = 0f;
            frb.angularDrag = 0.05f;
            frb.useGravity = true;
            frb.freezeRotation = true;
        }

        [ProbeSetup]
        static void Setup(MaterialFrictionProbe probe)
        {
            var inv = MakeMat("MatFrictionInv.physicMaterial", 0.4f, 2.0f, 0.5f);
            var high = MakeMat("MatFrictionHigh.physicMaterial", 2.0f, 2.0f, 0.5f);
            var low = MakeMat("MatFrictionLow.physicMaterial", 0.4f, 0.4f, 0.5f);
            MakeLane(probe.transform, "Inv", 0f, inv);
            MakeLane(probe.transform, "High", 3f, high);
            MakeLane(probe.transform, "Low", 6f, low);
        }
    }
}
