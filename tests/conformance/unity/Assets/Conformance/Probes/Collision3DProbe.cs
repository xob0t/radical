using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-collision")]
    public class Collision3DProbe : Probe
    {
        Collision3DLog floor, body, child;
        BoxCollider box;
        int step;
        public override int Frames { get { return 12; } }

        void Awake()
        {
            floor = new GameObject("Floor").AddComponent<Collision3DLog>();
            floor.gameObject.AddComponent<BoxCollider>();
            floor.enabled = false;
            body = new GameObject("Body").AddComponent<Collision3DLog>();
            child = new GameObject("Child").AddComponent<Collision3DLog>();
            child.transform.SetParent(body.transform);
            box = child.gameObject.AddComponent<BoxCollider>();
            body.transform.position = Vector3.up;
        }

        void FixedUpdate()
        {
            if (step > 0)
            {
                Conf.Line("step " + step + " floor" + floor.events + " body" + body.events + " child" + child.events);
                floor.events = body.events = child.events = "";
            }
            switch (++step)
            {
                case 2: body.gameObject.AddComponent<Rigidbody>(); break;
                case 5: body.transform.position = Vector3.up * 5; break;
                case 6: body.transform.position = Vector3.up; break;
                case 7: box.enabled = false; break;
                case 8: box.enabled = true; break;
                case 10: Finish(); break;
            }
        }
    }
}
