using UnityEditor;
using UnityEditor.SceneManagement;
using UnityEngine;
using UnityEngine.AI;

namespace RadicalConformance
{
    static class CarvedTangentSetup
    {
        [ConformanceScene]
        static string Make()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            RampSetup.Floor(Vector3.zero, 36, 36, 0);
            var box = new GameObject("TangentBox");
            box.transform.position = new Vector3(8, 1, 8);
            box.transform.rotation = Quaternion.Euler(0, 0.084f, 0);
            var obstacle = box.AddComponent<NavMeshObstacle>();
            obstacle.shape = NavMeshObstacleShape.Box;
            obstacle.size = new Vector3(1.8f, 2, 1.7f);
            obstacle.carving = true;
            obstacle.carvingTimeToStationary = 0;
            string path = ConformanceBuild.Gen + "/CarvedTangent.unity";
            EditorSceneManager.SaveScene(scene, path);
            UnityEditor.AI.NavMeshBuilder.BuildNavMesh();
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }
    }
}
