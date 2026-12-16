using UnityEditor;
using UnityEditor.SceneManagement;
using UnityEngine;

namespace RadicalConformance
{
    static class NavMeshSteeringSetup
    {
        [ConformanceScene]
        static string Make()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            var floor = GameObject.CreatePrimitive(PrimitiveType.Cube);
            floor.transform.position = new Vector3(0, -0.5f, 0);
            floor.transform.localScale = new Vector3(24, 1, 24);
            // Use the scene's baked NavMeshSettings, without a NavMeshSurface package dependency.
#pragma warning disable 618
            GameObjectUtility.SetStaticEditorFlags(floor, StaticEditorFlags.NavigationStatic);
            string path = ConformanceBuild.Gen + "/NavMeshSteering.unity";
            EditorSceneManager.SaveScene(scene, path);
            UnityEditor.AI.NavMeshBuilder.BuildNavMesh();
#pragma warning restore 618
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }
    }
}
