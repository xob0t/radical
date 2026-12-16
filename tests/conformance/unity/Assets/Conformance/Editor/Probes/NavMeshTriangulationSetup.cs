using UnityEditor;
using UnityEditor.SceneManagement;
using UnityEngine;

namespace RadicalConformance
{
    static class NavMeshTriangulationSetup
    {
        [ConformanceScene]
        static string Make()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
#pragma warning disable 618
            // A shared area boundary inside each tile and a tile seam across both areas.
            for (int i = 0; i < 2; ++i)
            {
                var floor = GameObject.CreatePrimitive(PrimitiveType.Cube);
                floor.transform.position = new Vector3(3 + 6 * i, 1.5f, 0);
                floor.transform.localScale = new Vector3(6, 1, 8);
                GameObjectUtility.SetStaticEditorFlags(floor, StaticEditorFlags.NavigationStatic);
                GameObjectUtility.SetNavMeshArea(floor, 2 * i);
            }
            string path = ConformanceBuild.Gen + "/NavMeshTriangulation.unity";
            EditorSceneManager.SaveScene(scene, path);
            UnityEditor.AI.NavMeshBuilder.BuildNavMesh();
#pragma warning restore 618
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }
    }
}
