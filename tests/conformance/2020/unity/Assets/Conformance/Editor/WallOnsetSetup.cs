using UnityEditor;
using UnityEditor.SceneManagement;
using UnityEngine;

namespace RadicalConformance
{
    static class WallOnsetSetup
    {
        [ConformanceScene]
        static string Make()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            // Each approach crosses the z=0 tile seam four metres before the turn.
            for (int i = 0; i < WallOnsetProbe.Lanes; i++)
            {
                float angle = WallOnsetProbe.Angle(i);
                float grade = Mathf.Tan(angle * Mathf.Deg2Rad);
                int x = WallOnsetProbe.X(i);
                RampSetup.Floor(new Vector3(x, 4 * grade, 0), 2.2f, 8 / Mathf.Cos(angle * Mathf.Deg2Rad), angle);
                RampSetup.Floor(new Vector3(x, 8 * grade, -5), 2.2f, 2, 0);
                RampSetup.Floor(new Vector3(x + WallOnsetProbe.Turn(i) * 4.45f, 0, 5.5f), 11.1f, 3, 0);
            }
            var box = new GameObject("CarveBox");
            box.transform.position = Vector3.up * 20;
            var obstacle = box.AddComponent<UnityEngine.AI.NavMeshObstacle>();
            obstacle.shape = UnityEngine.AI.NavMeshObstacleShape.Box;
            obstacle.size = new Vector3(0.5f, 2, 0.5f);
            obstacle.carving = true;
            obstacle.carveOnlyStationary = true;
            obstacle.carvingTimeToStationary = 0;
            string path = ConformanceBuild.Gen + "/WallOnset.unity";
            EditorSceneManager.SaveScene(scene, path);
            UnityEditor.AI.NavMeshBuilder.BuildNavMesh();
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }
    }
}
