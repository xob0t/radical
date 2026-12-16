using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-removal")]
    public class Removal3DProbe : Probe
    {
        readonly GameObject[] temporary = new GameObject[64];
        Transform top;
        int step;
        public override int Frames { get { return 48; } }

        static GameObject Box(Vector3 position)
        {
            var box = new GameObject("Box");
            box.transform.position = position;
            box.AddComponent<Rigidbody>();
            box.AddComponent<BoxCollider>();
            return box;
        }

        void FixedUpdate()
        {
            if (step == 0)
            {
                var floor = new GameObject("Floor");
                floor.transform.position = Vector3.down * .5f;
                floor.transform.localScale = new Vector3(60, 1, 60);
                floor.AddComponent<BoxCollider>();
                for (int i = 0; i < temporary.Length; i++)
                {
                    if (i == 2 && Conf.Case == "gaps")
                        for (int j = 0; j < 11; j++) new GameObject("Empty");
                    temporary[i] = Box(new Vector3(100 + 2 * i, 1, 0));
                }
            }
            else if (step == 1)
            {
                // Allow a simulation step to return the removed shapes to the PhysX pool.
                foreach (var box in temporary) box.SetActive(false);
            }
            else if (step == 2)
            {
                for (int i = 0; i < 8; i++) top = Box(new Vector3(.01f * i, .55f + 1.01f * i, 0)).transform;
            }
            else if (step == 42)
            {
                var p = top.position;
                Conf.Line("top " + Conf.P(p.x) + " " + Conf.P(p.y) + " " + Conf.P(p.z));
                Finish();
            }
            step++;
        }

        protected override void Step() { }
    }
}
