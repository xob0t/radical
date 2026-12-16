using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("release-stack")]
    public class ReleaseStackProbe : Probe
    {
        public override int Frames { get { return 48; } }
        int step;
        GameObject group;
        Transform top;

        static Transform Box(Vector3 position)
        {
            var box = new GameObject("Box");
            box.transform.position = position;
            box.AddComponent<Rigidbody>();
            box.AddComponent<BoxCollider>();
            return box.transform;
        }

        void FixedUpdate()
        {
            if (step == 0)
            {
                var floor = new GameObject("Floor");
                floor.transform.position = Vector3.down * .5f;
                floor.transform.localScale = new Vector3(60, 1, 60);
                floor.AddComponent<BoxCollider>();

                group = new GameObject("Temporary");
                for (int i = 0; i < 64; ++i)
                    Box(new Vector3(100 + 2 * i, 1, 0)).SetParent(group.transform, true);
                if (Conf.Case == "pairs")
                {
                    for (int i = 63; i > 0; i -= 2)
                        group.transform.GetChild(i).SetParent(group.transform.GetChild(i - 1), true);
                }
            }
            if (step == 2)
            {
                if (Conf.Case == "pair-order")
                {
                    // Explicitly release each child before its parent on a flat group.
                    for (int i = 0; i < group.transform.childCount; ++i)
                        group.transform.GetChild(i ^ 1).gameObject.SetActive(false);
                }
                else Destroy(group);
            }
            if (step == 4)
            {
                for (int i = 0; i < 8; ++i)
                    top = Box(new Vector3(.01f * i, .55f + 1.01f * i, 0));
            }
            if (step == 44)
            {
                var p = top.position;
                Conf.Line("top " + Conf.P(p.x) + " " + Conf.P(p.y) + " " + Conf.P(p.z));
                Finish();
            }
            ++step;
        }
    }
}
