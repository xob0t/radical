using UnityEditor;
using UnityEditor.SceneManagement;
using UnityEngine;
using UnityEngine.AI;

namespace RadicalConformance
{
    static class CarvedCapsuleSetup
    {
        internal static void SetBuildSettings(float agentRadius, float agentHeight)
        {
            var so = new SerializedObject(UnityEditor.AI.NavMeshBuilder.navMeshSettingsObject);
            so.FindProperty("m_BuildSettings.agentRadius").floatValue = agentRadius;
            so.FindProperty("m_BuildSettings.agentHeight").floatValue = agentHeight;
            so.ApplyModifiedPropertiesWithoutUndo();
        }

        static void AddCapsuleObstacle(string name, Vector3 pos, Vector3 euler, Vector3 scale,
                                       float radius, float height, Vector3 center)
        {
            var go = new GameObject(name);
            go.transform.position = pos;
            go.transform.rotation = Quaternion.Euler(euler);
            go.transform.localScale = scale;
            var obs = go.AddComponent<NavMeshObstacle>();
            obs.shape = NavMeshObstacleShape.Capsule;
            obs.center = center;
            obs.radius = radius;
            obs.height = height;
            obs.carving = true;
            obs.carveOnlyStationary = true;
            obs.carvingTimeToStationary = 0f;
        }

        [ConformanceScene]
        static string ShapeScene()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            SetBuildSettings(0.4f, 1.8f);
            RampSetup.Floor(Vector3.zero, 20f, 20f, 0f);
            string path = ConformanceBuild.Gen + "/CarvedCapsuleShape.unity";
            EditorSceneManager.SaveScene(scene, path);
            UnityEditor.AI.NavMeshBuilder.BuildNavMesh();

            // Subtest A: axis-aligned unit-scale capsule.
            AddCapsuleObstacle("CapA", new Vector3(0f, 0.5f, 0f), Vector3.zero, Vector3.one,
                               0.5f, 2.0f, Vector3.zero);
            // Subtest B: yaw-rotated non-uniformly scaled capsule.
            AddCapsuleObstacle("CapB", new Vector3(6f, 0.5f, 0f), new Vector3(0f, 20f, 0f),
                               new Vector3(1.5f, 1f, 0.8f), 0.5f, 2.0f, Vector3.zero);
            // Subtest C: vertical bounds check (bottom at y=1.5 <= agentHeight=1.8 vs y=2.0 > 1.8).
            AddCapsuleObstacle("CapCLow", new Vector3(-6f, 2.5f, 0f), Vector3.zero, Vector3.one,
                               0.5f, 2.0f, Vector3.zero);
            AddCapsuleObstacle("CapCHigh", new Vector3(-6f, 3.0f, 6f), Vector3.zero, Vector3.one,
                               0.5f, 2.0f, Vector3.zero);

            EditorSceneManager.MarkSceneDirty(scene);
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }

        [ConformanceScene]
        static string RampScene()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            // Default agentRadius=0.5, agentHeight=2.0 matching RampSetup.
            float grade = Mathf.Tan(16f * Mathf.Deg2Rad);
            RampSetup.Floor(new Vector3(0f, 4f * grade, -4f), 2.2f, 8f / Mathf.Cos(16f * Mathf.Deg2Rad), 16f);
            RampSetup.Floor(new Vector3(0f, 8f * grade, -9f), 2.2f, 2f, 0f);
            // Deeper landing (4m along Z) so the far wall (~3.5m) is farther than the carved capsule (~1.1m).
            RampSetup.Floor(new Vector3(-4.45f, 0f, 2.0f), 11.1f, 4.0f, 0f);
            string path = ConformanceBuild.Gen + "/CarvedCapsuleRamp.unity";
            EditorSceneManager.SaveScene(scene, path);
            UnityEditor.AI.NavMeshBuilder.BuildNavMesh();

            AddCapsuleObstacle("LandingCap", new Vector3(0.25f, 0.5f, 1.85f), Vector3.zero, Vector3.one,
                               0.5f, 2.0f, Vector3.zero);

            EditorSceneManager.MarkSceneDirty(scene);
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }
    }
}
