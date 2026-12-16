using UnityEditor;
using UnityEditor.SceneManagement;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class JointSwitchSetup
    {
        [ProbeSetup]
        static void Setup(JointSwitchProbe probe)
        {
            Forks(probe.transform, 2);
            var free = Child(probe.transform, "Free").AddComponent<Rigidbody>();
            free.isKinematic = true;
            free.useGravity = false;
        }

        [ProbeSetup]
        static void SetupOrder(JointSceneOrderProbe probe)
        {
            Forks(probe.transform, 1);
            probe.transform.GetChild(0).gameObject.SetActive(false);
            Marker(probe.transform, 8).gameObject.SetActive(false);
        }

        static CharacterJoint Marker(Transform parent, int index)
        {
            var node = Child(parent, "Marker");
            node.transform.localPosition = new Vector3(20 + 2 * index, 0, 0);
            node.AddComponent<SphereCollider>().radius = .1f;
            node.AddComponent<Rigidbody>().useGravity = false;
            return node.AddComponent<CharacterJoint>();
        }

        [ConformanceScene]
        static string OrderScene()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            var group = new GameObject("SceneJoints").transform;
            var joints = new CharacterJoint[8];
            for (int i = 0; i < joints.Length; ++i) joints[i] = Marker(group, i);
            string path = Gen + "/SceneJoints.unity";
            EditorSceneManager.SaveScene(scene, path);

            // Save once to get stable file IDs. Arrange the siblings in descending file order
            // so that registering the active joints by hierarchy gives the opposite solve.
            System.Array.Sort(joints, (a, b) => GlobalObjectId.GetGlobalObjectIdSlow(a).targetObjectId
                .CompareTo(GlobalObjectId.GetGlobalObjectIdSlow(b).targetObjectId));
            foreach (var joint in joints) joint.transform.SetAsFirstSibling();
            EditorSceneManager.MarkSceneDirty(scene);
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }

        static void Forks(Transform rootTransform, int count)
        {
            int[] parent = { -1, 0, 1, 2, 2, 2, 3, 4, 5 };
            int[] mass = { 6, 2, 9, 1, 1, 2, 2, 3, 1 };
            Vector3[] rest = {
                Vector3.zero, new Vector3(0, .5f, 0), Vector3.up,
                new Vector3(-.5f, 1, 0), new Vector3(.5f, 1, 0), new Vector3(0, 1.5f, 0),
                new Vector3(-1, 1, 0), new Vector3(1, 1, 0), new Vector3(0, 2, 0)
            };
            for (int fork = 0; fork < count; ++fork)
            {
                var root = Child(rootTransform, "Fork").transform;
                root.localPosition = Vector3.right * (fork * 4);
                var bodies = new Rigidbody[parent.Length];
                for (int i = 0; i < bodies.Length; ++i)
                {
                    var node = Child(root, "Link");
                    node.transform.localPosition = rest[i];
                    var sphere = node.AddComponent<SphereCollider>();
                    sphere.center = Vector3.up * .0625f;
                    sphere.radius = .125f;
                    var body = bodies[i] = node.AddComponent<Rigidbody>();
                    body.mass = mass[i];
                    body.useGravity = false;
                    body.isKinematic = fork == 1 && i == 2;
                    if (i == 0) continue;
                    var joint = node.AddComponent<CharacterJoint>();
                    joint.lowTwistLimit = joint.highTwistLimit = new SoftJointLimit();
                    joint.swing1Limit = joint.swing2Limit = new SoftJointLimit();
                    joint.connectedBody = bodies[parent[i]];
                }
            }
        }
    }
}
