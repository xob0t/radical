using UnityEditor;
using UnityEditor.SceneManagement;
using UnityEngine;

namespace RadicalConformance
{
    static class NavMeshCarvingSetup
    {
        [ConformanceScene]
        static string Make()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            var floor = GameObject.CreatePrimitive(PrimitiveType.Cube);
            floor.transform.position = new Vector3(0, -0.5f, 0);
            floor.transform.localScale = new Vector3(24, 1, 24);
            var box = new GameObject("CarveBox");
            box.transform.position = new Vector3(0, 1, 0);
            box.transform.rotation = Quaternion.Euler(0, 25, 0);
            box.transform.localScale = new Vector3(-2, 1, 1);
            var obstacle = box.AddComponent<UnityEngine.AI.NavMeshObstacle>();
            obstacle.shape = UnityEngine.AI.NavMeshObstacleShape.Box;
            obstacle.size = new Vector3(1, 2, 4);
            obstacle.carving = true;
            obstacle.carveOnlyStationary = true;
            obstacle.carvingTimeToStationary = 0.1f;
#pragma warning disable 618
            GameObjectUtility.SetStaticEditorFlags(floor, StaticEditorFlags.NavigationStatic);
            string path = ConformanceBuild.Gen + "/NavMeshCarving.unity";
            EditorSceneManager.SaveScene(scene, path);
            UnityEditor.AI.NavMeshBuilder.BuildNavMesh();
#pragma warning restore 618
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }
    }
}
