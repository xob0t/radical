using UnityEditor;
using UnityEditor.SceneManagement;
using UnityEngine;

namespace RadicalConformance
{
    static class RampSetup
    {
        internal static void Floor(Vector3 top, float width, float length, float angle)
        {
            var box = GameObject.CreatePrimitive(PrimitiveType.Cube);
            box.transform.rotation = Quaternion.Euler(angle, 0, 0);
            box.transform.position = top - box.transform.up * 0.25f;
            box.transform.localScale = new Vector3(width, 0.5f, length);
            GameObjectUtility.SetStaticEditorFlags(box, StaticEditorFlags.NavigationStatic);
        }

        [ConformanceScene]
        static string Make()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            // Separate lanes with identical XZ footprints. Only the grade changes.
            foreach (int lane in new[] { 0, 20 })
            {
                float angle = lane == 0 ? 0 : 16;
                float grade = Mathf.Tan(angle * Mathf.Deg2Rad);
                Floor(new Vector3(lane, 4 * grade, -4), 2.2f, 8 / Mathf.Cos(angle * Mathf.Deg2Rad), angle);
                Floor(new Vector3(lane, 8 * grade, -9), 2.2f, 2, 0);
                Floor(new Vector3(lane - 4.45f, 0, 1.5f), 11.1f, 3, 0);
            }
            string path = ConformanceBuild.Gen + "/Ramp.unity";
            EditorSceneManager.SaveScene(scene, path);
            UnityEditor.AI.NavMeshBuilder.BuildNavMesh();
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }
    }
}
