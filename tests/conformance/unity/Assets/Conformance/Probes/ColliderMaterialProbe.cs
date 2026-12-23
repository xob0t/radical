// Collider.material / sharedMaterial and runtime PhysicsMaterial property updates.
using UnityEngine;
#if UNITY_6000_0_OR_NEWER
using Surface = UnityEngine.PhysicsMaterial;
using Mode = UnityEngine.PhysicsMaterialCombine;
#else
using Surface = UnityEngine.PhysicMaterial;
using Mode = UnityEngine.PhysicMaterialCombine;
#endif

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-collider-material")]
    public class ColliderMaterialProbe : Probe
    {
        Rigidbody rbA, rbB;
        int step;
        public override int Frames { get { return 12; } }

        void Awake()
        {
            Physics.gravity = new Vector3(0f, -20f, 0f);

            var floor = new GameObject("Floor");
            floor.transform.position = new Vector3(0f, -0.5f, 0f);
            var floorCol = floor.AddComponent<BoxCollider>();
            floorCol.size = new Vector3(20f, 1f, 20f);
            Conf.Line("initial-shared " + Conf.B(floorCol.sharedMaterial == null));

            var shared = new Surface("Bouncy");
            shared.bounciness = 0.8f;
            shared.dynamicFriction = 0.2f;
            shared.staticFriction = 0.3f;
            shared.bounceCombine = Mode.Maximum;
            shared.frictionCombine = Mode.Minimum;
            Conf.Line("mat-props b=" + Conf.P(shared.bounciness) +
                      " df=" + Conf.P(shared.dynamicFriction) +
                      " sf=" + Conf.P(shared.staticFriction) +
                      " bc=" + (int)shared.bounceCombine +
                      " fc=" + (int)shared.frictionCombine);

            var goA = new GameObject("SphereA");
            goA.transform.position = new Vector3(-2f, 0.7f, 0f);
            var colA = goA.AddComponent<SphereCollider>();
            colA.sharedMaterial = shared;
            Conf.Line("shared-same " + Conf.B(colA.sharedMaterial == shared));
            rbA = goA.AddComponent<Rigidbody>();

            // Accessing .material clones sharedMaterial into a per-collider instance.
            var goB = new GameObject("SphereB");
            goB.transform.position = new Vector3(2f, 0.7f, 0f);
            var colB = goB.AddComponent<SphereCollider>();
            colB.sharedMaterial = shared;
            Surface instB = colB.material;
            Conf.Line("inst-diff " + Conf.B(instB != null && instB != shared));
            Conf.Line("inst-cached " + Conf.B(colB.material == instB && colB.sharedMaterial == instB));
            instB.bounciness = 0f;
            instB.bounceCombine = Mode.Minimum;
            Conf.Line("shared-unchanged " + Conf.P(shared.bounciness) + " instB=" + Conf.P(instB.bounciness));
            rbB = goB.AddComponent<Rigidbody>();

            // Setting sharedMaterial to null clears it back to default.
            var goC = new GameObject("Tmp");
            var colC = goC.AddComponent<BoxCollider>();
            colC.material = shared;
            Conf.Line("set-mat " + Conf.B(colC.sharedMaterial == shared));
            colC.sharedMaterial = null;
            Conf.Line("clear-mat " + Conf.B(colC.sharedMaterial == null));
            Destroy(goC);

            Physics.SyncTransforms();
        }

        void FixedUpdate()
        {
            step++;
            if (step == 10)
            {
#if UNITY_6000_0_OR_NEWER
                Vector3 vA = rbA.linearVelocity;
                Vector3 vB = rbB.linearVelocity;
#else
                Vector3 vA = rbA.velocity;
                Vector3 vB = rbB.velocity;
#endif
                // SphereA (bounciness 0.8) bounces up while SphereB (instanced bounciness 0) stays on floor.
                Conf.Line("bounceA y=" + Conf.P(rbA.transform.position.y) + " vy=" + Conf.P(vA.y));
                Conf.Line("bounceB y=" + Conf.P(rbB.transform.position.y) + " vy=" + Conf.P(vB.y));
                Finish();
            }
        }
    }
}
