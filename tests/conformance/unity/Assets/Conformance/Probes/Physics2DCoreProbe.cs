// Physics2D core simulation & query probe:
// 1. Interpolation & Extrapolation (including dynamic post-step velocity, MovePosition zero-velocity extrapolate,
//    and mid-step external Transform edits).
// 2. Thin BoxCollider2D, CapsuleCollider2D, and PolygonCollider2D hull acceptance vs rejection.
// 3. Large-step MovePosition / MoveRotation (> 2.0 units / > 90 deg) for Kinematic and Dynamic bodies.
// 4. Rigidbody2D.position / rotation setters on Static, Kinematic (with subsequent scale edit), and Dynamic bodies.
// 5. Rigidbody2D.AddTorque units for ForceMode2D.Impulse and ForceMode2D.Force.
// 6. Waking sleeping dynamic bodies when supporting static colliders move, scale, change layer, or lose collision
//    via IgnoreLayerCollision.
// 7. Queries: multi-fixture CapsuleCollider2D internal seam suppression when queriesStartInColliders=false, moving
//    multi-collider Rigidbody2D.Cast count & host-origin centroid, and GetRayIntersection (triggers, XY-parallel
//    rays, infinite-distance fraction).
#pragma warning disable 618
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics2d-core")]
    public class Physics2DCoreProbe : Probe
    {
        public override int Frames { get { return 20; } }

        int m_fixed;
        int m_update;

        // Section 1: Interpolation & Extrapolation
        Rigidbody2D m_interp;
        Rigidbody2D m_extrap;
        Rigidbody2D m_extrapDyn;
        Rigidbody2D m_extrapMove;
        Rigidbody2D m_interpEdit;

        // Section 2: Thin hulls
        BoxCollider2D m_box01, m_box006, m_box002, m_box001;
        CapsuleCollider2D m_thinCap;
        PolygonCollider2D m_sliverPoly, m_microPoly;

        // Section 3: Large MovePosition / MoveRotation
        Rigidbody2D m_moveKin, m_moveDyn, m_moveDynWall;

        // Section 4: rb.position / rb.rotation setters
        Rigidbody2D m_setStatic, m_setKinScale, m_setDynOverride;

        // Section 5: AddTorque
        Rigidbody2D m_torqueImpulse, m_torqueForce;

        // Section 6: Waking sleeping dynamic bodies
        Rigidbody2D m_wakeA, m_wakeB, m_wakeC, m_wakeD, m_wakeE;
        GameObject m_floorA, m_floorB, m_floorC, m_floorD, m_floorE;

        // Section 7: Queries
        CapsuleCollider2D m_qCap;
        Rigidbody2D m_rbCastMulti;
        BoxCollider2D m_rayIsectTrig, m_rayIsectSolid;

        const int LayerWakeDyn = 14;
        const int LayerWakeFloor = 15;
        const int LayerWakeOther = 16;
        const int LayerSeam = 17;
        const int LayerCastTarget = 18;
        const int LayerCastSelf = 19;
        const int LayerRayIsect = 20;
        const int LayerWakeDynD = 21;
        const int LayerWakeFloorD = 22;

        void Awake()
        {
            Physics2D.gravity = new Vector2(0f, -10f);
            Physics2D.IgnoreLayerCollision(LayerWakeDyn, LayerWakeFloor, false);
            Physics2D.IgnoreLayerCollision(LayerWakeDyn, LayerWakeOther, true);
            Physics2D.IgnoreLayerCollision(LayerWakeDynD, LayerWakeFloorD, false);

            // --- 1. Interpolation / Extrapolation (y ~ 0..40) ---
            m_interp = MakeBody("Interp", new Vector2(0f, 0f), RigidbodyType2D.Kinematic);
            m_interp.interpolation = RigidbodyInterpolation2D.Interpolate;
            m_interp.linearVelocity = new Vector2(10f, 0f);
            m_interp.angularVelocity = 90f;

            m_extrap = MakeBody("Extrap", new Vector2(0f, 10f), RigidbodyType2D.Kinematic);
            m_extrap.interpolation = RigidbodyInterpolation2D.Extrapolate;
            m_extrap.linearVelocity = new Vector2(10f, 0f);

            m_extrapDyn = MakeBody("ExtrapDyn", new Vector2(0f, 20f), RigidbodyType2D.Dynamic);
            m_extrapDyn.interpolation = RigidbodyInterpolation2D.Extrapolate;
            m_extrapDyn.gravityScale = 1f;
            m_extrapDyn.linearDamping = 0f;
            m_extrapDyn.gameObject.AddComponent<BoxCollider2D>();

            m_extrapMove = MakeBody("ExtrapMove", new Vector2(0f, 30f), RigidbodyType2D.Kinematic);
            m_extrapMove.interpolation = RigidbodyInterpolation2D.Extrapolate;

            m_interpEdit = MakeBody("InterpEdit", new Vector2(0f, 40f), RigidbodyType2D.Kinematic);
            m_interpEdit.interpolation = RigidbodyInterpolation2D.Interpolate;
            m_interpEdit.linearVelocity = new Vector2(10f, 0f);

            // --- 2. Thin hulls (x ~ 100) ---
            m_box01 = MakeBox("Box01", new Vector3(100f, 0f, 0f), new Vector2(0.01f, 1f), 0, false);
            m_box006 = MakeBox("Box006", new Vector3(105f, 0f, 0f), new Vector2(0.006f, 1f), 0, false);
            m_box002 = MakeBox("Box002", new Vector3(110f, 0f, 0f), new Vector2(0.002f, 1f), 0, false);
            m_box001 = MakeBox("Box001", new Vector3(115f, 0f, 0f), new Vector2(0.001f, 1f), 0, false);

            var capGo = new GameObject("ThinCap");
            capGo.transform.SetParent(transform, false);
            capGo.transform.position = new Vector3(120f, 0f, 0f);
            m_thinCap = capGo.AddComponent<CapsuleCollider2D>();
            m_thinCap.size = new Vector2(0.01f, 2f);
            m_thinCap.direction = CapsuleDirection2D.Vertical;

            var sliverGo = new GameObject("SliverPoly");
            sliverGo.transform.SetParent(transform, false);
            sliverGo.transform.position = new Vector3(130f, 0f, 0f);
            m_sliverPoly = sliverGo.AddComponent<PolygonCollider2D>();
            m_sliverPoly.SetPath(0, new Vector2[] { new Vector2(0f, 0f), new Vector2(1f, 0f), new Vector2(0.5f, 0.005f) });

            var microGo = new GameObject("MicroPoly");
            microGo.transform.SetParent(transform, false);
            microGo.transform.position = new Vector3(135f, 0f, 0f);
            m_microPoly = microGo.AddComponent<PolygonCollider2D>();
            m_microPoly.SetPath(0, new Vector2[] { new Vector2(0f, 0f), new Vector2(1f, 0f), new Vector2(0.5f, 0.00001f) });

            // --- 3. Large MovePosition / MoveRotation (y ~ 200..220) ---
            m_moveKin = MakeBody("MoveKin", new Vector2(0f, 200f), RigidbodyType2D.Kinematic);
            m_moveKin.gameObject.AddComponent<BoxCollider2D>();

            m_moveDyn = MakeBody("MoveDyn", new Vector2(0f, 210f), RigidbodyType2D.Dynamic);
            m_moveDyn.gravityScale = 0f;
            m_moveDyn.gameObject.AddComponent<BoxCollider2D>();

            m_moveDynWall = MakeBody("MoveDynWall", new Vector2(0f, 220f), RigidbodyType2D.Dynamic);
            m_moveDynWall.gravityScale = 0f;
            m_moveDynWall.gameObject.AddComponent<BoxCollider2D>().size = new Vector2(1f, 1f);
            MakeBox("MoveWall", new Vector3(3f, 220f, 0f), new Vector2(0.5f, 5f), 0, false);

            // --- 4. rb.position / rotation setters (y ~ 300..320) ---
            m_setStatic = MakeBody("SetStatic", new Vector2(0f, 300f), RigidbodyType2D.Static);
            m_setStatic.gameObject.AddComponent<BoxCollider2D>();

            m_setKinScale = MakeBody("SetKinScale", new Vector2(0f, 310f), RigidbodyType2D.Kinematic);
            m_setKinScale.gameObject.AddComponent<BoxCollider2D>();

            m_setDynOverride = MakeBody("SetDynOverride", new Vector2(0f, 320f), RigidbodyType2D.Dynamic);
            m_setDynOverride.gravityScale = 0f;
            m_setDynOverride.gameObject.AddComponent<BoxCollider2D>();

            // --- 5. AddTorque (y ~ 350..360) ---
            m_torqueImpulse = MakeBody("TorqueImpulse", new Vector2(0f, 350f), RigidbodyType2D.Dynamic);
            m_torqueImpulse.gravityScale = 0f;
            m_torqueImpulse.angularDamping = 0f;
            m_torqueImpulse.inertia = 1f;

            m_torqueForce = MakeBody("TorqueForce", new Vector2(0f, 360f), RigidbodyType2D.Dynamic);
            m_torqueForce.gravityScale = 0f;
            m_torqueForce.angularDamping = 0f;
            m_torqueForce.inertia = 1f;

            // --- 6. Wake sleeping bodies (y ~ 400, x ~ 0..40) ---
            MakeWakePair("A", 0f, false, LayerWakeDyn, LayerWakeFloor, out m_wakeA, out m_floorA);
            MakeWakePair("B", 10f, true, LayerWakeDyn, LayerWakeFloor, out m_wakeB, out m_floorB);
            MakeWakePair("C", 20f, false, LayerWakeDyn, LayerWakeFloor, out m_wakeC, out m_floorC);
            MakeWakePair("D", 30f, false, LayerWakeDynD, LayerWakeFloorD, out m_wakeD, out m_floorD);
            MakeWakePair("E", 40f, false, LayerWakeDyn, LayerWakeFloor, out m_wakeE, out m_floorE);

            // --- 7. Queries (y ~ 500..540) ---
            var qCapGo = new GameObject("QCap");
            qCapGo.transform.SetParent(transform, false);
            qCapGo.transform.position = new Vector3(10f, 500f, 0f);
            qCapGo.layer = LayerSeam;
            m_qCap = qCapGo.AddComponent<CapsuleCollider2D>();
            m_qCap.size = new Vector2(1f, 3f);
            m_qCap.direction = CapsuleDirection2D.Vertical;

            // Multi-collider Rigidbody2D.Cast at (0, 520) toward target at (5, 520)
            m_rbCastMulti = MakeBody("RbCastMulti", new Vector2(0f, 520f), RigidbodyType2D.Kinematic);
            m_rbCastMulti.gameObject.layer = LayerCastSelf;
            var c1 = m_rbCastMulti.gameObject.AddComponent<BoxCollider2D>();
            c1.size = new Vector2(1f, 1f);
            c1.offset = new Vector2(0f, 0f);
            var c2 = m_rbCastMulti.gameObject.AddComponent<BoxCollider2D>();
            c2.size = new Vector2(1f, 1f);
            c2.offset = new Vector2(1f, 0f);
            MakeBox("CastTarget", new Vector3(5f, 520f, 0f), new Vector2(1f, 2f), LayerCastTarget, false);

            // GetRayIntersection targets at (0, 540, 0) and (5, 540, 0)
            m_rayIsectSolid = MakeBox("RayIsectSolid", new Vector3(0f, 540f, 0f), new Vector2(2f, 2f), LayerRayIsect, false);
            m_rayIsectTrig = MakeBox("RayIsectTrig", new Vector3(5f, 540f, 0f), new Vector2(2f, 2f), LayerRayIsect, true);
        }

        Rigidbody2D MakeBody(string name, Vector2 at, RigidbodyType2D type)
        {
            var go = new GameObject(name);
            go.transform.SetParent(transform, false);
            go.transform.position = new Vector3(at.x, at.y, 0f);
            var rb = go.AddComponent<Rigidbody2D>();
            rb.bodyType = type;
            return rb;
        }

        BoxCollider2D MakeBox(string name, Vector3 pos, Vector2 size, int layer, bool trigger)
        {
            var go = new GameObject(name);
            go.transform.SetParent(transform, false);
            go.transform.position = pos;
            go.layer = layer;
            var box = go.AddComponent<BoxCollider2D>();
            box.size = size;
            box.isTrigger = trigger;
            return box;
        }

        void MakeWakePair(string tag, float x, bool staticRb, int dynLayer, int floorLayer,
                          out Rigidbody2D dyn, out GameObject floor)
        {
            floor = new GameObject("Floor" + tag);
            floor.transform.SetParent(transform, false);
            floor.transform.position = new Vector3(x, 400f, 0f);
            floor.layer = floorLayer;
            if (staticRb) floor.AddComponent<Rigidbody2D>().bodyType = RigidbodyType2D.Static;
            var fb = floor.AddComponent<BoxCollider2D>();
            fb.size = new Vector2(4f, 1f);

            dyn = MakeBody("Wake" + tag, new Vector2(x, 401f), RigidbodyType2D.Dynamic);
            dyn.gameObject.layer = dynLayer;
            dyn.gameObject.AddComponent<BoxCollider2D>().size = new Vector2(1f, 1f);
        }

        void FixedUpdate()
        {
            m_fixed++;
            if (m_fixed <= 5)
            {
                Conf.Begin("fixed_interp");
                Conf.Add("step", m_fixed);
                Conf.Add("itx", Conf.P(m_interp.transform.position.x));
                Conf.Add("itr", Conf.P(m_interp.transform.eulerAngles.z));
                Conf.Add("irbx", Conf.P(m_interp.position.x));
                Conf.Add("emtx", Conf.P(m_extrapMove.transform.position.x));
                Conf.Add("iedx", Conf.P(m_interpEdit.transform.position.x));
                Conf.End();

                m_extrapMove.MovePosition(m_extrapMove.position + new Vector2(0.2f, 0f));
            }

            if (m_fixed == 1)
            {
                // Section 2: Thin hulls
                Conf.Begin("hulls");
                Conf.Add("b01", m_box01.shapeCount + ":" + (int)m_box01.errorState + ":" + Conf.B(Physics2D.OverlapPoint(new Vector2(100f, 0f)) == m_box01));
                Conf.Add("b006", m_box006.shapeCount + ":" + (int)m_box006.errorState + ":" + Conf.B(Physics2D.OverlapPoint(new Vector2(105f, 0f)) == m_box006));
                Conf.Add("b002", m_box002.shapeCount + ":" + (int)m_box002.errorState + ":" + Conf.B(Physics2D.OverlapPoint(new Vector2(110f, 0f)) == m_box002));
                Conf.Add("b001", m_box001.shapeCount + ":" + (int)m_box001.errorState);
                Conf.Add("cap", (int)m_thinCap.errorState + ":" +
                    Conf.B(Physics2D.OverlapPoint(new Vector2(120f, 0f)) == m_thinCap) + ":" +
                    Conf.B(Physics2D.OverlapPoint(new Vector2(120f, 0.996f)) == m_thinCap));
                Conf.Add("sliver", m_sliverPoly.shapeCount + ":" + (int)m_sliverPoly.errorState + ":" +
                    Conf.B(Physics2D.OverlapPoint(new Vector2(130.5f, 0.002f)) == m_sliverPoly));
                Conf.Add("micro", m_microPoly.shapeCount);
                Conf.End();

                // Section 3: Request large MovePosition / MoveRotation
                m_moveKin.MovePosition(new Vector2(10f, 200f));
                m_moveKin.MoveRotation(135f);
                m_moveDyn.MovePosition(new Vector2(10f, 210f));
                m_moveDyn.MoveRotation(135f);
                m_moveDynWall.MovePosition(new Vector2(10f, 220f));

                // Section 4: rb.position / rotation setters
                m_setStatic.position = new Vector2(5f, 300f);
                m_setStatic.rotation = 45f;
                Conf.Begin("set_static_imm");
                Conf.Add("rbx", Conf.P(m_setStatic.position.x));
                Conf.Add("tx", Conf.P(m_setStatic.transform.position.x));
                Conf.Add("rbr", Conf.P(m_setStatic.rotation));
                Conf.Add("tr", Conf.P(m_setStatic.transform.eulerAngles.z));
                Conf.End();

                m_setKinScale.position = new Vector2(5f, 310f);
                m_setKinScale.transform.localScale = new Vector3(-1f, 1f, 1f);

                m_setDynOverride.position = new Vector2(5f, 320f);
                m_setDynOverride.transform.position = new Vector3(9f, 320f, 0f);

                // Section 5: AddTorque
                m_torqueImpulse.AddTorque(10f, ForceMode2D.Impulse);
                Conf.Begin("torque_imm");
                Conf.Add("imp_w", Conf.P(m_torqueImpulse.angularVelocity));
                Conf.End();
                m_torqueForce.AddTorque(10f, ForceMode2D.Force);

                // Section 7: Queries
                bool prevSi = Physics2D.queriesStartInColliders;
                Physics2D.queriesStartInColliders = false;
                var hits = new RaycastHit2D[8];
                int seamMask = 1 << LayerSeam;
                Conf.Begin("seams_si0");
                Conf.Add("cap_ray", Physics2D.RaycastNonAlloc(new Vector2(10f, 500f), Vector2.up, hits, 3f, seamMask));
                Conf.Add("cap_cir", Physics2D.CircleCastNonAlloc(new Vector2(10f, 500f), 0.1f, Vector2.up, hits, 3f, seamMask));
                Conf.End();
                Physics2D.queriesStartInColliders = prevSi;

                var cfCast = new ContactFilter2D();
                cfCast.SetLayerMask(1 << LayerCastTarget);
                int cn = m_rbCastMulti.Cast(Vector2.right, cfCast, hits, 10f);
                Conf.Begin("rb_cast_move");
                Conf.Add("n", cn);
                for (int i = 0; i < cn; i++)
                {
                    Vector2 startCt = hits[i].centroid - Vector2.right * hits[i].distance;
                    Conf.Add("h" + i, hits[i].collider.name + ";start=" + Conf.P(startCt.x) + "," + Conf.P(startCt.y));
                }
                Conf.End();

                bool prevTrig = Physics2D.queriesHitTriggers;
                int riMask = 1 << LayerRayIsect;
                Conf.Begin("ray_isect");
                Physics2D.queriesHitTriggers = true;
                var hTOn = Physics2D.GetRayIntersection(new Ray(new Vector3(5f, 540f, -5f), Vector3.forward), 20f, riMask);
                Physics2D.queriesHitTriggers = false;
                var hTOff = Physics2D.GetRayIntersection(new Ray(new Vector3(5f, 540f, -5f), Vector3.forward), 20f, riMask);
                Physics2D.queriesHitTriggers = prevTrig;
                Conf.Add("trig_on", hTOn.collider != null ? hTOn.collider.name : "none");
                Conf.Add("trig_off", hTOff.collider != null ? hTOff.collider.name : "none");

                var hXy0 = Physics2D.GetRayIntersection(new Ray(new Vector3(0f, 540f, 0f), Vector3.right), 10f, riMask);
                var hXyM5 = Physics2D.GetRayIntersection(new Ray(new Vector3(0f, 540f, -5f), Vector3.right), 10f, riMask);
                Conf.Add("xy_z0", hXy0.collider != null ? hXy0.collider.name : "none");
                Conf.Add("xy_zm5", hXyM5.collider != null ? hXyM5.collider.name : "none");

                var hInf = Physics2D.GetRayIntersection(new Ray(new Vector3(0f, 540f, -5f), Vector3.forward), Mathf.Infinity, riMask);
                var hFin = Physics2D.GetRayIntersection(new Ray(new Vector3(0f, 540f, -5f), Vector3.forward), 20f, riMask);
                Conf.Add("inf", hInf.collider != null ? Conf.P(hInf.distance) + ";" + Conf.P(hInf.fraction) : "none");
                Conf.Add("fin", hFin.collider != null ? Conf.P(hFin.distance) + ";" + Conf.P(hFin.fraction) : "none");
                Conf.End();
            }
            else if (m_fixed == 2)
            {
                Conf.Begin("move_after");
                Conf.Add("kx", Conf.P(m_moveKin.position.x));
                Conf.Add("kr", Conf.P(m_moveKin.rotation));
                Conf.Add("ktx", Conf.P(m_moveKin.transform.position.x));
                Conf.Add("dx", Conf.P(m_moveDyn.position.x));
                Conf.Add("dr", Conf.P(m_moveDyn.rotation));
                Conf.Add("dwx", Conf.P(m_moveDynWall.position.x));
                Conf.End();

                Conf.Begin("set_after");
                Conf.Add("stat_rbx", Conf.P(m_setStatic.position.x));
                Conf.Add("stat_tx", Conf.P(m_setStatic.transform.position.x));
                Conf.Add("stat_tr", Conf.P(m_setStatic.transform.eulerAngles.z));
                Conf.Add("kin_rbx", Conf.P(m_setKinScale.position.x));
                Conf.Add("kin_tx", Conf.P(m_setKinScale.transform.position.x));
                Conf.Add("dyn_rbx", Conf.P(m_setDynOverride.position.x));
                Conf.Add("dyn_tx", Conf.P(m_setDynOverride.transform.position.x));
                Conf.End();

                Conf.Begin("torque_after");
                Conf.Add("imp_w", Conf.P(m_torqueImpulse.angularVelocity));
                Conf.Add("frc_w", Conf.P(m_torqueForce.angularVelocity));
                Conf.End();

                // Force wake targets to sleep on their floors.
                m_wakeA.Sleep();
                m_wakeB.Sleep();
                m_wakeC.Sleep();
                m_wakeD.Sleep();
                m_wakeE.Sleep();
            }
            else if (m_fixed == 3)
            {
                Conf.Begin("wake_before");
                Conf.Add("sleep", Conf.B(m_wakeA.IsSleeping()) + Conf.B(m_wakeB.IsSleeping()) +
                    Conf.B(m_wakeC.IsSleeping()) + Conf.B(m_wakeD.IsSleeping()) + Conf.B(m_wakeE.IsSleeping()));
                Conf.End();

                // Mutate each floor in a different way.
                m_floorA.transform.position = new Vector3(0f, 390f, 0f);
                m_floorB.transform.position = new Vector3(10f, 390f, 0f);
                m_floorC.transform.localScale = new Vector3(1f, 0.2f, 1f);
                Physics2D.IgnoreLayerCollision(LayerWakeDynD, LayerWakeFloorD, true);
                m_floorE.layer = LayerWakeOther;
            }
            else if (m_fixed == 5)
            {
                Conf.Begin("wake_after");
                Conf.Add("sleep", Conf.B(m_wakeA.IsSleeping()) + Conf.B(m_wakeB.IsSleeping()) +
                    Conf.B(m_wakeC.IsSleeping()) + Conf.B(m_wakeD.IsSleeping()) + Conf.B(m_wakeE.IsSleeping()));
                Conf.Add("ay", Conf.P(m_wakeA.position.y));
                Conf.Add("by", Conf.P(m_wakeB.position.y));
                Conf.Add("cy", Conf.P(m_wakeC.position.y));
                Conf.Add("dy", Conf.P(m_wakeD.position.y));
                Conf.Add("ey", Conf.P(m_wakeE.position.y));
                Conf.End();

                Physics2D.IgnoreLayerCollision(LayerWakeDyn, LayerWakeFloor, false);
                Physics2D.IgnoreLayerCollision(LayerWakeDyn, LayerWakeOther, false);
                Physics2D.IgnoreLayerCollision(LayerWakeDynD, LayerWakeFloorD, false);
            }
        }

        protected override void Step()
        {
            m_update++;
            if (m_update <= 9)
            {
                Conf.Begin("update_interp");
                Conf.Add("f", m_update);
                Conf.Add("itx", Conf.P(m_interp.transform.position.x));
                Conf.Add("itr", Conf.P(m_interp.transform.eulerAngles.z));
                Conf.Add("irbx", Conf.P(m_interp.position.x));
                Conf.Add("etx", Conf.P(m_extrap.transform.position.x));
                Conf.Add("edty", Conf.P(m_extrapDyn.transform.position.y));
                Conf.Add("edvy", Conf.P(m_extrapDyn.linearVelocity.y));
                Conf.Add("emtx", Conf.P(m_extrapMove.transform.position.x));
                Conf.Add("iedx", Conf.P(m_interpEdit.transform.position.x));
                Conf.End();

                if (m_update == 3)
                {
                    // Mid-step external Transform edit: must survive reset_interpolation and sync into Box2D.
                    m_interpEdit.transform.position = new Vector3(50f, 40f, 0f);
                }
            }
            if (m_fixed >= 6) Finish();
        }
    }
}
