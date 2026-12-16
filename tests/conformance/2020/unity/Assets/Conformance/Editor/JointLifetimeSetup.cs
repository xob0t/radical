using UnityEditor;
using UnityEditor.SceneManagement;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class JointLifetimeSetup
    {
        static Rigidbody Body(Transform root, Vector3 position)
        {
            var node = Child(root, "Link");
            node.transform.localPosition = position;
            node.AddComponent<SphereCollider>().radius = .125f;
            var body = node.AddComponent<Rigidbody>();
            body.useGravity = false;
            return body;
        }

        [ConformanceScene]
        static string InterleavedJoints()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            var even = new GameObject("Even").transform;
            var odd = new GameObject("Odd").transform;
            var joints = new CharacterJoint[4];
            for (int i = 0; i < joints.Length; ++i)
                joints[i] = Body(even, new Vector3(10 + i, 0, 0)).gameObject.AddComponent<CharacterJoint>();
            string path = Gen + "/InterleavedJoints.unity";
            EditorSceneManager.SaveScene(scene, path);
            // File IDs are stable after the first save. Alternate the roots in that order
            // so that visiting either whole root first gives a different constraint order.
            System.Array.Sort(joints, (a, b) => GlobalObjectId.GetGlobalObjectIdSlow(a).targetObjectId
                .CompareTo(GlobalObjectId.GetGlobalObjectIdSlow(b).targetObjectId));
            for (int i = 0; i < joints.Length; ++i)
            {
                joints[i].gameObject.name = "OrderedJoint" + i;
                if (i % 2 == 1) joints[i].transform.SetParent(odd, true);
            }
            EditorSceneManager.MarkSceneDirty(scene);
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }

        [ProbeSetup]
        static void Setup(JointLifetimeProbe probe)
        {
            var fork = Child(probe.transform, "Fork");
            fork.SetActive(false);
            int[] parent = { -1, 0, 1, 1, 2 };
            Vector3[] rest = { Vector3.zero, Vector3.up, Vector3.up + Vector3.right,
                               Vector3.up + Vector3.left, 2 * Vector3.up + Vector3.right };
            var links = new Rigidbody[rest.Length];
            for (int i = 0; i < links.Length; ++i)
            {
                links[i] = Body(fork.transform, rest[i]);
                if (i == 0) continue;
                var joint = links[i].gameObject.AddComponent<CharacterJoint>();
                joint.lowTwistLimit = joint.highTwistLimit = new SoftJointLimit();
                joint.swing1Limit = joint.swing2Limit = new SoftJointLimit();
                joint.connectedBody = links[parent[i]];
            }

            var group = Child(probe.transform, "Temporary");
            // One independent joint for each joint in the fork, plus one outside the group.
            for (int i = 0; i < links.Length; ++i)
            {
                var root = i == links.Length - 1 ? probe.transform : group.transform;
                var marker = Body(root, new Vector3(10 + i, 0, 0)).gameObject;
                marker.AddComponent<CharacterJoint>();
                marker.SetActive(false);
            }
        }
    }
}
