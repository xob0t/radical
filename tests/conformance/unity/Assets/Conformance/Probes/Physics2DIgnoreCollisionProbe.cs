// Physics2D.IgnoreCollision waking sleeping bodies, symmetric refiltering, no-op preservation, and self-ignore:
// - Pair 1 (x = 0): a dynamic box falls onto a static floor and rests until asleep. At step 80 we test
//   IgnoreCollision(box, box, true) (self-ignore) and IgnoreCollision(floor, box, false) (no-op), then call
//   IgnoreCollision(floor, box, true) which must wake the sleeping dynamic body so it falls through and fires
//   OnCollisionExit2D.
// - Pair 2 (x = 100): a zero-gravity dynamic box overlaps a static box with IgnoreCollision(ovFloor, ovBox, true)
//   until asleep. At step 80 we call IgnoreCollision(ovFloor, ovBox, false) which must wake the sleeping dynamic
//   body, resolve the overlap, and fire OnCollisionEnter2D.
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics2d-ignore-collision")]
    public class Physics2DIgnoreCollisionProbe : Probe
    {
        public static Physics2DIgnoreCollisionProbe Instance;

        Collider2D m_floorCol, m_boxCol;
        Rigidbody2D m_boxRb;
        Collider2D m_ovFloorCol, m_ovBoxCol;
        Rigidbody2D m_ovBoxRb;
        int m_step;

        public override int Frames { get { return 130; } }
        public int StepCount { get { return m_step; } }

        void Awake()
        {
            Instance = this;
            Physics2D.gravity = new Vector2(0f, -10f);

            // Pair 1: static floor (no Rigidbody2D) and dynamic box dropping onto it.
            var floorGo = new GameObject("Floor");
            floorGo.transform.SetParent(transform, false);
            floorGo.transform.position = new Vector3(0f, 0f, 0f);
            var floorBox = floorGo.AddComponent<BoxCollider2D>();
            floorBox.size = new Vector2(20f, 1f);
            m_floorCol = floorBox;

            var boxGo = new GameObject("Box");
            boxGo.transform.SetParent(transform, false);
            boxGo.transform.position = new Vector3(0f, 1.5f, 0f);
            m_boxRb = boxGo.AddComponent<Rigidbody2D>();
            m_boxRb.bodyType = RigidbodyType2D.Dynamic;
            var boxCol = boxGo.AddComponent<BoxCollider2D>();
            boxCol.size = new Vector2(1f, 1f);
            m_boxCol = boxCol;
            boxGo.AddComponent<Physics2DIgnoreCollisionLog>();

            // Pair 2: static box and overlapping zero-gravity dynamic box, initially ignored.
            var ovFloorGo = new GameObject("OvFloor");
            ovFloorGo.transform.SetParent(transform, false);
            ovFloorGo.transform.position = new Vector3(100f, 0f, 0f);
            var ovFloorBox = ovFloorGo.AddComponent<BoxCollider2D>();
            ovFloorBox.size = new Vector2(2f, 2f);
            m_ovFloorCol = ovFloorBox;

            var ovBoxGo = new GameObject("OvBox");
            ovBoxGo.transform.SetParent(transform, false);
            ovBoxGo.transform.position = new Vector3(100f, 0.5f, 0f);
            m_ovBoxRb = ovBoxGo.AddComponent<Rigidbody2D>();
            m_ovBoxRb.bodyType = RigidbodyType2D.Dynamic;
            m_ovBoxRb.gravityScale = 0f;
            var ovBoxCol = ovBoxGo.AddComponent<BoxCollider2D>();
            ovBoxCol.size = new Vector2(1f, 1f);
            m_ovBoxCol = ovBoxCol;
            ovBoxGo.AddComponent<Physics2DIgnoreCollisionLog>();

            Physics2D.IgnoreCollision(m_ovFloorCol, m_ovBoxCol, true);
        }

        void FixedUpdate()
        {
            m_step++;
            if (m_step == 80)
            {
                Conf.Begin("resting");
                Conf.Add("sleeping", Conf.B(m_boxRb.IsSleeping()));
                Conf.Add("ignore", Conf.B(Physics2D.GetIgnoreCollision(m_floorCol, m_boxCol)));
                Conf.Add("y", Conf.P(m_boxRb.position.y));
                Conf.End();

                Physics2D.IgnoreCollision(m_boxCol, m_boxCol, true);
                Conf.Begin("self_ignore");
                Conf.Add("sleeping", Conf.B(m_boxRb.IsSleeping()));
                Conf.Add("get_self", Conf.B(Physics2D.GetIgnoreCollision(m_boxCol, m_boxCol)));
                Conf.End();

                Physics2D.IgnoreCollision(m_floorCol, m_boxCol, false);
                Conf.Begin("noop_false");
                Conf.Add("sleeping", Conf.B(m_boxRb.IsSleeping()));
                Conf.Add("ignore", Conf.B(Physics2D.GetIgnoreCollision(m_floorCol, m_boxCol)));
                Conf.End();

                Physics2D.IgnoreCollision(m_floorCol, m_boxCol, true);
                Conf.Begin("ignore_true");
                Conf.Add("sleeping", Conf.B(m_boxRb.IsSleeping()));
                Conf.Add("ignore", Conf.B(Physics2D.GetIgnoreCollision(m_floorCol, m_boxCol)));
                Conf.End();

                Conf.Begin("ov_before");
                Conf.Add("sleeping", Conf.B(m_ovBoxRb.IsSleeping()));
                Conf.Add("ignore", Conf.B(Physics2D.GetIgnoreCollision(m_ovFloorCol, m_ovBoxCol)));
                Conf.Add("y", Conf.P(m_ovBoxRb.position.y));
                Conf.End();

                Physics2D.IgnoreCollision(m_ovFloorCol, m_ovBoxCol, false);
                Conf.Begin("ov_ignore_false");
                Conf.Add("sleeping", Conf.B(m_ovBoxRb.IsSleeping()));
                Conf.Add("ignore", Conf.B(Physics2D.GetIgnoreCollision(m_ovFloorCol, m_ovBoxCol)));
                Conf.End();
            }
            else if (m_step == 110)
            {
                Conf.Begin("after_fall");
                Conf.Add("sleeping", Conf.B(m_boxRb.IsSleeping()));
                Conf.Add("below_floor", Conf.B(m_boxRb.position.y < -1f));
                Conf.Add("y", Conf.P(m_boxRb.position.y));
                Conf.End();

                Conf.Begin("ov_resolved");
                Conf.Add("pushed_out", Conf.B(m_ovBoxRb.position.y > 1.2f));
                Conf.Add("y", Conf.P(m_ovBoxRb.position.y));
                Conf.End();
            }
        }

        protected override void Step()
        {
            if (m_step >= 115) Finish();
        }
    }
}
