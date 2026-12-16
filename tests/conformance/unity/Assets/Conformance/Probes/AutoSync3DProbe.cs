using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-auto-sync")]
    public class AutoSync3DProbe : Probe
    {
        static string Hits(Vector3 point)
        {
            return Conf.B(Physics.Raycast(point + Vector3.up * 3, Vector3.down, 6));
        }

        static void Check(Transform parent)
        {
            Vector3 origin = parent.position;
            Vector3 next = origin + 3 * Vector3.right;
            Physics.autoSyncTransforms = false;
            Physics.SyncTransforms();
            parent.position = next;
            Conf.Line(parent.name + " off " + Hits(origin) + Hits(next));
            Physics.autoSyncTransforms = true;
            Conf.Line("enabled " + Hits(origin) + Hits(next));
            var child = parent.GetChild(0);
            child.localPosition = Vector3.right;
            parent.localRotation = Quaternion.AngleAxis(90, Vector3.up);
            parent.localScale = new Vector3(2, 1, 1);
            var moved = next - 2 * Vector3.forward;
            Conf.Line("hierarchy " + Hits(next) + Hits(moved) + Hits(moved - 0.8f * Vector3.forward));
            // Disabling before a query leaves the edit pending.
            parent.position = origin;
            Physics.autoSyncTransforms = false;
            Conf.Line("disabled " + Hits(moved) + Hits(moved - 3 * Vector3.right));
            Physics.SyncTransforms();
            Conf.Line("explicit " + Hits(moved) + Hits(moved - 3 * Vector3.right));

            var body = parent.GetComponent<Rigidbody>();
            if (!body) return;
            parent.position = next;
            parent.localRotation = Quaternion.identity;
            Conf.Line("body off " + Conf.P(body.position.x) + " " + Conf.P(body.rotation.y));
            Physics.autoSyncTransforms = true;
            float rotation = body.rotation.y;
            Physics.autoSyncTransforms = false;
            Conf.Line("rotation read " + Conf.P(rotation) + " " + Conf.P(body.position.x) + " " +
                      Hits(next + 2 * Vector3.right));
            parent.position = origin;
            Physics.autoSyncTransforms = true;
            float position = body.position.x;
            Physics.autoSyncTransforms = false;
            Conf.Line("position read " + Conf.P(position) + " " + Hits(origin + 2 * Vector3.right));
        }

        protected override void Step()
        {
            if (Frame != 0) return;
            bool saved = Physics.autoSyncTransforms;
            Conf.Line("initial " + Conf.B(saved));
            for (int i = 0; i < transform.childCount; i++) Check(transform.GetChild(i));
            Physics.autoSyncTransforms = saved;
            Finish();
        }
    }
}
