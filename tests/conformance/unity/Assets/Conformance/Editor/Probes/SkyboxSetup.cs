using UnityEditor.SceneManagement;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class SkyboxSetup
    {
        [ConformanceScene]
        static string Make()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            var mat = new Material(Shader.Find("Hidden/Conformance/Skybox"));
            Save(mat, "Skybox.mat");
            RenderSettings.skybox = mat;
            string path = Gen + "/Skybox.unity";
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }
    }
}
