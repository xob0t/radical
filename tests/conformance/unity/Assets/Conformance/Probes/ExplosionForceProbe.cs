// Rigidbody.AddExplosionForce: distance falloff, radius boundary, radius==0,
// upwardsModifier, collider vs no collider, off-center collider, and all four ForceModes.
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-explosion")]
    public class ExplosionForceProbe : Probe
    {
        struct CaseBody
        {
            public string name;
            public Rigidbody rb;
            public float force, radius, upwards;
            public Vector3 origin;
            public ForceMode mode;
        }

        CaseBody[] cases;
        int step;
        public override int Frames { get { return 6; } }

        static Rigidbody MakeBody(string name, Vector3 pos, bool withCollider, Vector3 colCenter, Vector3 colSize)
        {
            var go = new GameObject(name);
            go.transform.position = pos;
            if (withCollider)
            {
                var bc = go.AddComponent<BoxCollider>();
                bc.center = colCenter;
                bc.size = colSize;
            }
            var rb = go.AddComponent<Rigidbody>();
            rb.mass = 2f;
            rb.useGravity = false;
#if UNITY_6000_0_OR_NEWER
            rb.linearDamping = 0f;
            rb.angularDamping = 0f;
#else
            rb.drag = 0f;
            rb.angularDrag = 0f;
#endif
            return rb;
        }

        void Awake()
        {
            Physics.gravity = Vector3.zero;
            cases = new[]
            {
                new CaseBody {
                    name = "no-col-impulse",
                    rb = MakeBody("NoCol", new Vector3(2, 0, 0), false, Vector3.zero, Vector3.one),
                    force = 10f, origin = new Vector3(0, 0, 0), radius = 5f, upwards = 0f, mode = ForceMode.Impulse
                },
                new CaseBody {
                    name = "box-impulse",
                    rb = MakeBody("BoxImp", new Vector3(2, 0, 10), true, Vector3.zero, Vector3.one),
                    force = 10f, origin = new Vector3(0, 0, 10), radius = 5f, upwards = 0f, mode = ForceMode.Impulse
                },
                new CaseBody {
                    name = "offset-box",
                    rb = MakeBody("OffBox", new Vector3(3, 0, 20), true, new Vector3(0, 1, 0), new Vector3(2, 2, 2)),
                    force = 10f, origin = new Vector3(0, 0, 20), radius = 10f, upwards = 0f, mode = ForceMode.Impulse
                },
                new CaseBody {
                    name = "upwards",
                    rb = MakeBody("UpMod", new Vector3(2, 0, 30), true, Vector3.zero, Vector3.one),
                    force = 10f, origin = new Vector3(0, 0, 30), radius = 5f, upwards = 1.5f, mode = ForceMode.Impulse
                },
                new CaseBody {
                    name = "at-radius",
                    rb = MakeBody("AtRad", new Vector3(5, 0, 40), true, Vector3.zero, Vector3.one),
                    force = 10f, origin = new Vector3(0, 0, 40), radius = 5f, upwards = 0f, mode = ForceMode.Impulse
                },
                new CaseBody {
                    name = "outside",
                    rb = MakeBody("Outside", new Vector3(6, 0, 50), true, Vector3.zero, Vector3.one),
                    force = 10f, origin = new Vector3(0, 0, 50), radius = 5f, upwards = 0f, mode = ForceMode.Impulse
                },
                new CaseBody {
                    name = "zero-radius",
                    rb = MakeBody("ZeroRad", new Vector3(10, 0, 60), true, Vector3.zero, Vector3.one),
                    force = 10f, origin = new Vector3(0, 0, 60), radius = 0f, upwards = 0f, mode = ForceMode.Impulse
                },
                new CaseBody {
                    name = "mode-force",
                    rb = MakeBody("ModeF", new Vector3(2, 0, 70), true, Vector3.zero, Vector3.one),
                    force = 10f, origin = new Vector3(0, 0, 70), radius = 5f, upwards = 0f, mode = ForceMode.Force
                },
                new CaseBody {
                    name = "mode-velchange",
                    rb = MakeBody("ModeVC", new Vector3(2, 0, 80), true, Vector3.zero, Vector3.one),
                    force = 10f, origin = new Vector3(0, 0, 80), radius = 5f, upwards = 0f, mode = ForceMode.VelocityChange
                },
                new CaseBody {
                    name = "mode-accel",
                    rb = MakeBody("ModeAcc", new Vector3(2, 0, 90), true, Vector3.zero, Vector3.one),
                    force = 10f, origin = new Vector3(0, 0, 90), radius = 5f, upwards = 0f, mode = ForceMode.Acceleration
                },
                new CaseBody {
                    name = "coincident-up",
                    rb = MakeBody("CoincUp", new Vector3(0, 0, 100), true, Vector3.zero, Vector3.one),
                    force = 10f, origin = new Vector3(0, 0, 100), radius = 5f, upwards = 1f, mode = ForceMode.Impulse
                },
            };
            Physics.SyncTransforms();
        }

        void FixedUpdate()
        {
            if (step == 0)
            {
                foreach (var c in cases)
                    c.rb.AddExplosionForce(c.force, c.origin, c.radius, c.upwards, c.mode);
            }
            else if (step == 1)
            {
                foreach (var c in cases)
                {
#if UNITY_6000_0_OR_NEWER
                    Vector3 v = c.rb.linearVelocity;
#else
                    Vector3 v = c.rb.velocity;
#endif
                    Vector3 w = c.rb.angularVelocity;
                    Conf.Begin("exp");
                    Conf.Add("name", c.name);
                    Conf.Add("v", Conf.P(v.x) + "," + Conf.P(v.y) + "," + Conf.P(v.z));
                    Conf.Add("w", Conf.P(w.x) + "," + Conf.P(w.y) + "," + Conf.P(w.z));
                    Conf.End();
                }
                Finish();
            }
            step++;
        }
    }
}
