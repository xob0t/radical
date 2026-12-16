// Builds the conformance player: makes the probes' assets (clips, AnimatorControllers, timelines) and the scenes from
// code, then builds a Windows x64 Mono player of them. Nothing here is checked in as Unity data: the repo holds this
// script and the probes, and tools/conformance/conformance.py runs it in the editor in batch mode:
//   Unity.exe -batchmode -nographics -quit -projectPath <project> -executeMethod RadicalConformance.ConformanceBuild.Player
//             -confOut <player folder>
// Probes register themselves (ConformanceBuildAttributes.cs): every [ConformanceProbe("<name>")] class gets a root
// Probes/<name> in the main scene, dressed by its [ProbeSetup] method if it has one (Editor/Probes/<Name>Setup.cs).
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Reflection;
using UnityEditor;
using UnityEditor.Animations;
using UnityEditor.SceneManagement;
using UnityEngine;
using Object = UnityEngine.Object;

namespace RadicalConformance
{
    public static class ConformanceBuild
    {
        public const string Gen = "Assets/Generated";
        public const string ProductName = "RadicalConformance";

        static string Arg(string name)
        {
            string[] args = Environment.GetCommandLineArgs();
            for (int i = 0; i + 1 < args.Length; i++)
                if (args[i] == name) return args[i + 1];
            return null;
        }

        public static void Player()
        {
            string output = Arg("-confOut");
            if (string.IsNullOrEmpty(output)) throw new Exception("-confOut <player folder> is required");
            Settings();
            var scenes = new List<string> { MakeScene() };
            foreach (MethodInfo m in Marked<ConformanceSceneAttribute>())
            {
                if (m.GetParameters().Length != 0 || m.ReturnType != typeof(string))
                    throw new Exception(Name(m) + ": a [ConformanceScene] method is static string Make()");
                scenes.Add((string)m.Invoke(null, null));
            }
            var options = new BuildPlayerOptions
            {
                scenes = scenes.ToArray(),
                locationPathName = Path.Combine(output, ProductName + ".exe"),
                target = BuildTarget.StandaloneWindows64,
                options = BuildOptions.None,
            };
            var report = BuildPipeline.BuildPlayer(options);
            if (report.summary.result != UnityEditor.Build.Reporting.BuildResult.Succeeded)
                throw new Exception("build failed: " + report.summary.result);
        }

        static void Settings()
        {
            PlayerSettings.productName = ProductName;
            PlayerSettings.companyName = "Radical";
#if UNITY_2020_3
            PlayerSettings.SetScriptingBackend(BuildTargetGroup.Standalone, ScriptingImplementation.Mono2x);
            PlayerSettings.SetApiCompatibilityLevel(BuildTargetGroup.Standalone, ApiCompatibilityLevel.NET_4_6);
#else
            PlayerSettings.SetScriptingBackend(UnityEditor.Build.NamedBuildTarget.Standalone, ScriptingImplementation.Mono2x);
            PlayerSettings.SetApiCompatibilityLevel(UnityEditor.Build.NamedBuildTarget.Standalone,
                ApiCompatibilityLevel.NET_Unity_4_8);
#endif
            PlayerSettings.SplashScreen.show = false;
            PlayerSettings.runInBackground = true;
            PlayerSettings.fullScreenMode = FullScreenMode.Windowed;
            PlayerSettings.defaultScreenWidth = 320;
            PlayerSettings.defaultScreenHeight = 180;
            PlayerSettings.usePlayerLog = true;
            PlayerSettings.colorSpace = ColorSpace.Gamma;
            // Direct3D 11 only, the API Radical's PC backend stands for (the system-info probe records its answers).
            PlayerSettings.SetUseDefaultGraphicsAPIs(BuildTarget.StandaloneWindows64, false);
            PlayerSettings.SetGraphicsAPIs(BuildTarget.StandaloneWindows64,
                new[] { UnityEngine.Rendering.GraphicsDeviceType.Direct3D11 });
            // Unity's audio off in the player: the probes are silent anyway (Runner also mutes the listener).
            Object audio = AssetDatabase.LoadAllAssetsAtPath("ProjectSettings/AudioManager.asset")[0];
            var so = new SerializedObject(audio);
            so.FindProperty("m_DisableAudio").boolValue = true;
            so.ApplyModifiedPropertiesWithoutUndo();
            // The defaults the probes assume (Time probe): a 0.02 s fixed step, 1/3 s maximum delta.
            // Time's setters in the editor write the TimeManager asset.
            Time.fixedDeltaTime = 0.02f;
            Time.maximumDeltaTime = 1f / 3f;
            Time.timeScale = 1f;
            AssetDatabase.SaveAssets();
        }

        // ---- discovery ----

        static string Name(MethodInfo m)
        {
            return m.DeclaringType.FullName + "." + m.Name;
        }

        // The static methods carrying T, in a fixed order (declaring type, then name).
        static List<MethodInfo> Marked<T>() where T : Attribute
        {
            List<MethodInfo> found = TypeCache.GetMethodsWithAttribute<T>().OrderBy(Name, StringComparer.Ordinal).ToList();
            foreach (MethodInfo m in found)
                if (!m.IsStatic) throw new Exception(Name(m) + ": [" + typeof(T).Name + "] methods must be static");
            return found;
        }

        // Every probe by its name, and each one's [ProbeSetup] method (or null).
        static SortedDictionary<string, KeyValuePair<Type, MethodInfo>> Probes()
        {
            var probes = new SortedDictionary<string, KeyValuePair<Type, MethodInfo>>(StringComparer.Ordinal);
            foreach (Type t in TypeCache.GetTypesWithAttribute<ConformanceProbeAttribute>())
            {
                string name = t.GetCustomAttribute<ConformanceProbeAttribute>().Name;
                if (!typeof(Probe).IsAssignableFrom(t) || t.IsAbstract)
                    throw new Exception(t.FullName + ": [ConformanceProbe] goes on a concrete Probe subclass");
                if (string.IsNullOrEmpty(name) || name.IndexOf('/') >= 0)
                    throw new Exception(t.FullName + ": a probe's name is not empty and has no '/'");
                if (probes.ContainsKey(name))
                    throw new Exception("probe " + name + " is declared by both " + probes[name].Key.FullName + " and " +
                                        t.FullName);
                probes[name] = new KeyValuePair<Type, MethodInfo>(t, null);
            }
            foreach (MethodInfo m in Marked<ProbeSetupAttribute>())
            {
                ParameterInfo[] ps = m.GetParameters();
                Type t = ps.Length == 1 ? ps[0].ParameterType : null;
                var probe = t != null ? t.GetCustomAttribute<ConformanceProbeAttribute>() : null;
                if (probe == null)
                    throw new Exception(Name(m) + ": a [ProbeSetup] method takes one argument, a [ConformanceProbe] class");
                if (probes[probe.Name].Value != null)
                    throw new Exception("probe " + probe.Name + " has two [ProbeSetup] methods: " +
                                        Name(probes[probe.Name].Value) + " and " + Name(m));
                probes[probe.Name] = new KeyValuePair<Type, MethodInfo>(t, m);
            }
            return probes;
        }

        // The main scene: a camera, the runner, and Probes/<name> for every probe, each inactive until the runner
        // picks it.
        static string MakeScene()
        {
            if (!AssetDatabase.IsValidFolder(Gen)) AssetDatabase.CreateFolder("Assets", "Generated");
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            GameObject cam = new GameObject("Camera");
            cam.AddComponent<Camera>().clearFlags = CameraClearFlags.SolidColor;
            Transform probes = new GameObject("Probes").transform;
            GameObject runner = new GameObject("Runner");
            runner.AddComponent<Runner>().probes = probes;

            foreach (var p in Probes())
            {
                GameObject root = Child(probes, p.Key);
                root.SetActive(false);
                Component probe = root.AddComponent(p.Value.Key);
                if (p.Value.Value != null) p.Value.Value.Invoke(null, new object[] { probe });
            }
            AssetDatabase.SaveAssets();

            string path = Gen + "/Conformance.unity";
            EditorSceneManager.SaveScene(scene, path);
            foreach (MethodInfo m in Marked<MainSceneSavedAttribute>())
                m.Invoke(null, new object[] { scene, path });
            return path;
        }

        // ---- helpers for the probes' setups ----

        public static GameObject Child(Transform parent, string name)
        {
            var go = new GameObject(name);
            go.transform.SetParent(parent, false);
            return go;
        }

        // An asset saved under Assets/Generated/<file>, replacing the last build's.
        public static void Save(Object asset, string file)
        {
            string path = Gen + "/" + file;
            AssetDatabase.DeleteAsset(path);
            AssetDatabase.CreateAsset(asset, path);
        }

        // A new AnimatorController at Assets/Generated/<file>, replacing the last build's.
        public static AnimatorController NewController(string file)
        {
            string path = Gen + "/" + file;
            AssetDatabase.DeleteAsset(path);
            return AnimatorController.CreateAnimatorControllerAtPath(path);
        }

        // A clip on the child "Body" (not the root, so no root motion or Timeline offsets apply) of Body.x.
        public static AnimationClip Clip(string name, float length, float from, float to)
        {
            var clip = new AnimationClip { name = name };
            var curve = AnimationCurve.Linear(0f, from, length, to);
            clip.SetCurve("Body", typeof(Transform), "m_LocalPosition.x", curve);
            return clip;
        }

        // Every key of the curve constant on both sides.
        public static AnimationCurve Constant(AnimationCurve curve)
        {
            for (int i = 0; i < curve.length; i++)
            {
                AnimationUtility.SetKeyLeftTangentMode(curve, i, AnimationUtility.TangentMode.Constant);
                AnimationUtility.SetKeyRightTangentMode(curve, i, AnimationUtility.TangentMode.Constant);
            }
            return curve;
        }

        // An animated actor: an Animator on `name`, always animating, no root motion, with a child "Body" (Clip's target).
        public static Animator Actor(Transform parent, string name, RuntimeAnimatorController controller, out Transform body)
        {
            GameObject go = Child(parent, name);
            Animator a = go.AddComponent<Animator>();
            a.runtimeAnimatorController = controller;
            a.cullingMode = AnimatorCullingMode.AlwaysAnimate;
            a.updateMode = AnimatorUpdateMode.Normal;
            a.applyRootMotion = false;
            body = Child(go.transform, "Body").transform;
            return a;
        }
    }
}
