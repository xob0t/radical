using UnityEditor;
using UnityEditor.SceneManagement;
using UnityEngine;
using UnityEngine.AI;

namespace RadicalConformance
{
    static class CarvedTopologySetup
    {
        [ConformanceScene]
        static string Make()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            CarvedCapsuleSetup.SetBuildSettings(0.4f, 1.8f);

            // West approach & SW corner floor: south edge at z=-2.74 -> baked wall at z~-2.27 (0.37m south of carved z=-1.9).
            RampSetup.Floor(new Vector3(-3.45f, 0f, 1.13f), 5.1f, 7.74f, 0f);
            // East/south-strip floor: south edge at z=-2.60 -> baked wall at z~-2.13 (0.23m walkable strip under carved z=-1.9).
            RampSetup.Floor(new Vector3(2.55f, 0f, 1.20f), 6.9f, 7.60f, 0f);

            // Stepped perimeter tabs to create ~14-18 polygons around the SW corner neighbourhood.
            RampSetup.Floor(new Vector3(-6.6f, 0f, -1.4f), 1.2f, 1.4f, 0f);
            RampSetup.Floor(new Vector3(-6.6f, 0f, 0.8f), 1.2f, 1.4f, 0f);
            RampSetup.Floor(new Vector3(-6.6f, 0f, 3.0f), 1.2f, 1.4f, 0f);
            RampSetup.Floor(new Vector3(-4.2f, 0f, 5.6f), 1.4f, 1.2f, 0f);
            RampSetup.Floor(new Vector3(-1.4f, 0f, 5.6f), 1.4f, 1.2f, 0f);
            RampSetup.Floor(new Vector3(1.6f, 0f, 5.6f), 1.4f, 1.2f, 0f);
            RampSetup.Floor(new Vector3(6.6f, 0f, -0.8f), 1.2f, 1.4f, 0f);
            RampSetup.Floor(new Vector3(6.6f, 0f, 1.8f), 1.2f, 1.4f, 0f);
            // South-west alcove well west of the corner to subdivide the SW approach polygon.
            RampSetup.Floor(new Vector3(-3.8f, 0f, -3.28f), 1.6f, 1.2f, 0f);

            string path = ConformanceBuild.Gen + "/CarvedTopology.unity";
            EditorSceneManager.SaveScene(scene, path);
            UnityEditor.AI.NavMeshBuilder.BuildNavMesh();

            // Stationary carving Box obstacle: size=(1,1,3) -> 1m along X, 3m along Z.
            var box = new GameObject("CarvedBox");
            box.transform.position = new Vector3(0f, 0.5f, 0f);
            box.transform.rotation = Quaternion.identity;
            var obs = box.AddComponent<NavMeshObstacle>();
            obs.shape = NavMeshObstacleShape.Box;
            obs.center = Vector3.zero;
            obs.size = new Vector3(1f, 1f, 3f);
            obs.carving = true;
            obs.carveOnlyStationary = true;
            obs.carvingTimeToStationary = 0f;

            EditorSceneManager.MarkSceneDirty(scene);
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }
    }
}
