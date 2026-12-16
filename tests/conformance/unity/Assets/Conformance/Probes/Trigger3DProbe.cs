using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-trigger")]
    public class Trigger3DProbe : Probe
    {
        Trigger3DLog zone, body, child;
        BoxCollider visitor;
        int step;
        public override int Frames { get { return 12; } }

        void Awake()
        {
            zone = new GameObject("Zone").AddComponent<Trigger3DLog>();
            zone.gameObject.AddComponent<BoxCollider>().isTrigger = true;
            zone.enabled = false;
            body = new GameObject("Body").AddComponent<Trigger3DLog>();
            child = new GameObject("Child").AddComponent<Trigger3DLog>();
            child.transform.SetParent(body.transform);
            if (Conf.Case == "sphere")
            {
                child.gameObject.AddComponent<SphereCollider>();
                child.transform.localPosition = Vector3.right * 1.75f;
                body.gameObject.AddComponent<Rigidbody>();
            }
            else visitor = child.gameObject.AddComponent<BoxCollider>();
        }

        // Report each recipient separately so callback ordering across objects is immaterial.
        void FixedUpdate()
        {
            if (step > 0)
            {
                Conf.Line("step " + step + " zone" + zone.events + " body" + body.events + " child" + child.events);
                zone.events = body.events = child.events = "";
            }
            if (Conf.Case == "sphere")
            {
                // Only a radius scaled by the largest absolute axis spans the gap along X.
                switch (++step)
                {
                    case 2: child.transform.localScale = new Vector3(1, -3, 1); break;
                    case 4: child.transform.localScale = Vector3.one; break;
                    case 5: child.transform.localScale = new Vector3(1, 1, 3); break;
                    case 6: Finish(); break;
                }
                return;
            }
            switch (++step)
            {
                case 2: body.gameObject.AddComponent<Rigidbody>(); break;
                case 4: body.transform.position = Vector3.right * 5; break;
                case 5: body.transform.position = Vector3.zero; break;
                case 6: visitor.enabled = false; break;
                case 7: visitor.enabled = true; break;
                case 8: visitor.enabled = false; visitor.isTrigger = true; break;
                case 9: visitor.enabled = true; break;
                case 11: Finish(); break;
            }
        }
    }
}
