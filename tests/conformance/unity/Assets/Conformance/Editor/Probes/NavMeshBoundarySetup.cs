using UnityEditor;
using UnityEditor.SceneManagement;
using UnityEngine;

namespace RadicalConformance
{
    static class NavMeshBoundarySetup
    {
#pragma warning disable 618
        static void Box(Vector3 position, Vector3 size)
        {
            var box = GameObject.CreatePrimitive(PrimitiveType.Cube);
            box.transform.position = position;
            box.transform.localScale = size;
            GameObjectUtility.SetStaticEditorFlags(box, StaticEditorFlags.NavigationStatic);
        }

        [ConformanceScene]
        static string Make()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            Box(new Vector3(0, -0.5f, 0), new Vector3(24, 1, 24));
            Box(new Vector3(0, 1, -2), new Vector3(0.6f, 2, 4));
            Box(new Vector3(2.5f, 1, 0), new Vector3(0.2f, 2, 10));
            string path = ConformanceBuild.Gen + "/NavMeshBoundary.unity";
            EditorSceneManager.SaveScene(scene, path);
            UnityEditor.AI.NavMeshBuilder.BuildNavMesh();
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }
#pragma warning restore 618
    }
}
