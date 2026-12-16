using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-interpolation")]
    public class InterpolationProbe : Probe
    {
        Rigidbody falling, moving;
        int step, frame;

        void Awake()
        {
            falling = transform.GetChild(0).GetComponent<Rigidbody>();
            moving = transform.GetChild(1).GetComponent<Rigidbody>();
            Physics.gravity = Vector3.down * 25;
        }

        void Sample(string phase)
        {
            Conf.Begin(phase);
            Conf.Add("step", step);
            Conf.Add("fall", Conf.P(falling.transform.position.y));
            Conf.Add("body", Conf.P(falling.position.y));
            Conf.Add("move", Conf.P(moving.transform.position.x));
            Conf.Add("target", Conf.P(moving.position.x));
            Conf.Add("turn", Conf.P(moving.transform.rotation.y));
            Conf.Add("rotation", Conf.P(moving.rotation.y));
            Conf.End();
        }

        void FixedUpdate()
        {
            Sample("fixed");
            step++;
            moving.MovePosition(Vector3.right * step);
            moving.MoveRotation(Quaternion.Euler(0, 30 * step, 0));
        }

        void Update()
        {
            Sample("update");
            Physics.SyncTransforms();
            if (++frame == 8) Finish();
        }
    }
}
