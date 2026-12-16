using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-interpolation")]
    public class InterpolationProbe : Probe
    {
        Rigidbody falling, moving, turning;
        int step, frame;

        void Awake()
        {
            falling = transform.GetChild(0).GetComponent<Rigidbody>();
            moving = transform.GetChild(1).GetComponent<Rigidbody>();
            turning = transform.GetChild(2).GetComponent<Rigidbody>();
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
            Conf.Add("boundary", Conf.P(turning.transform.rotation.y));
            Conf.End();
        }

        void FixedUpdate()
        {
            Sample("fixed");
            step++;
            moving.MovePosition(Vector3.right * step);
            moving.MoveRotation(Quaternion.Euler(0, 30 * step, 0));
            // Adjacent intervals straddle a quaternion dot product of 0.95.
            turning.MoveRotation(Quaternion.Euler(0, step == 1 ? 36.38f : 72.78f, 0));
        }

        void Update()
        {
            Sample("update");
            // Refiltering a collider must preserve the interval between fixed poses.
            moving.gameObject.layer = 8 + frame % 2;
            Physics.SyncTransforms();
            if (++frame == 8) Finish();
        }
    }
}
