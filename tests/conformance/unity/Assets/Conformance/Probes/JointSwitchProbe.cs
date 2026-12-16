using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-joint-switch")]
    public class JointSwitchProbe : Probe
    {
        int step;
        public override int Frames { get { return 8; } }

        void FixedUpdate()
        {
            var a = transform.GetChild(0);
            var b = transform.GetChild(1);
            var hub = b.GetChild(2).GetComponent<Rigidbody>();
            var free = transform.GetChild(2).GetComponent<Rigidbody>();
            bool filters = Conf.Case == "filters";
            if (step == 0)
            {
                Conf.Line("pinned " + Conf.B(hub.isKinematic));
                if (filters)
                    Conf.Line("initial layer " + hub.gameObject.layer + " discrete " +
                              Conf.B(hub.collisionDetectionMode == CollisionDetectionMode.Discrete));
                free.MovePosition(Vector3.right * .1f);
            }
            if (step == 1)
            {
                for (int i = 0; i < a.childCount; ++i)
                {
                    var offset = new Vector3((7 * i % 5 - 2) / 64f, (3 * i % 7 - 3) / 128f, (i % 3 - 1) / 64f);
                    a.GetChild(i).localPosition += offset;
                    b.GetChild(i).localPosition += offset;
                }
                Physics.SyncTransforms();
                if (filters) hub.gameObject.layer = 2;
                hub.isKinematic = false;
                if (filters) hub.collisionDetectionMode = CollisionDetectionMode.ContinuousDynamic;
                free.MovePosition(Vector3.right * 2);
                free.isKinematic = false;
            }
            if (step == 2)
            {
                float error = 0;
                for (int i = 0; i < a.childCount; ++i)
                    error = Mathf.Max(error, Vector3.Distance(a.GetChild(i).localPosition, b.GetChild(i).localPosition));
                Conf.Line("released " + Conf.B(!hub.isKinematic) + " aligned " + Conf.B(error < .0001f));
                if (filters)
                    Conf.Line("released layer " + hub.gameObject.layer + " continuousDynamic " +
                              Conf.B(hub.collisionDetectionMode == CollisionDetectionMode.ContinuousDynamic));
                Conf.Line("free " + Conf.P(free.position.x));
                Finish();
            }
            ++step;
        }

        protected override void Step() { }
    }
}
