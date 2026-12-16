using UnityEditor;
using UnityEditor.SceneManagement;
using UnityEngine;

namespace RadicalConformance
{
    static class NavMeshBoundaryRefreshSetup
    {
#pragma warning disable 618
        static void Floor(float left, float right, float near, float far, int area = 0)
        {
            var box = GameObject.CreatePrimitive(PrimitiveType.Cube);
            box.transform.position = new Vector3((left + right) / 2, -0.5f, (near + far) / 2);
            box.transform.localScale = new Vector3(right - left, 1, far - near);
            GameObjectUtility.SetStaticEditorFlags(box, StaticEditorFlags.NavigationStatic);
            GameObjectUtility.SetNavMeshArea(box, area);
        }

        [ConformanceScene]
        static string Make()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            // The equal-cost strip splits the two side edges without changing the walkable outline.
            Floor(1.5f, 6.5f, -0.5f, 2.5f);
            Floor(6.5f, 8, -0.5f, 2.5f, 3);
            Floor(8, 14.5f, -0.5f, 2.5f);
            Floor(11.5f, 14.5f, 2.5f, 8);
            string path = ConformanceBuild.Gen + "/NavMeshBoundaryRefresh.unity";
            EditorSceneManager.SaveScene(scene, path);
            UnityEditor.AI.NavMeshBuilder.BuildNavMesh();
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }
#pragma warning restore 618
    }
}
