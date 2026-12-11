// Builds the conformance player: makes the probes' assets (clips, an AnimatorController, timelines) and the one scene
// from code, then builds a Windows x64 Mono player of it. Nothing here is checked in as Unity data: the repo holds this
// script and the probes, and tools/conformance/conformance.py runs it in the editor in batch mode:
//   Unity.exe -batchmode -nographics -quit -projectPath <project> -executeMethod RadicalConformance.ConformanceBuild.Player
//             -confOut <player folder>
using System.IO;
using UnityEditor;
using UnityEditor.Animations;
using UnityEditor.SceneManagement;
using UnityEngine;
using UnityEngine.Playables;
using UnityEngine.Timeline;

namespace RadicalConformance
{
    public static class ConformanceBuild
    {
        const string Gen = "Assets/Generated";
        public const string ProductName = "RadicalConformance";

        static string Arg(string name)
        {
            string[] args = System.Environment.GetCommandLineArgs();
            for (int i = 0; i + 1 < args.Length; i++)
                if (args[i] == name) return args[i + 1];
            return null;
        }

        public static void Player()
        {
            string output = Arg("-confOut");
            if (string.IsNullOrEmpty(output)) throw new System.Exception("-confOut <player folder> is required");
            Settings();
            string scene = MakeScene();
            string extra = MakeExtraScene();
            string order = MakeStartOrderScene();
            var options = new BuildPlayerOptions
            {
                scenes = new[] { scene, extra, order },
                locationPathName = Path.Combine(output, ProductName + ".exe"),
                target = BuildTarget.StandaloneWindows64,
                options = BuildOptions.None,
            };
            var report = BuildPipeline.BuildPlayer(options);
            if (report.summary.result != UnityEditor.Build.Reporting.BuildResult.Succeeded)
                throw new System.Exception("build failed: " + report.summary.result);
        }

        static void Settings()
        {
            PlayerSettings.productName = ProductName;
            PlayerSettings.companyName = "Radical";
            PlayerSettings.SetScriptingBackend(UnityEditor.Build.NamedBuildTarget.Standalone, ScriptingImplementation.Mono2x);
            PlayerSettings.SetApiCompatibilityLevel(UnityEditor.Build.NamedBuildTarget.Standalone,
                ApiCompatibilityLevel.NET_Unity_4_8);
            PlayerSettings.SplashScreen.show = false;
            PlayerSettings.runInBackground = true;
            PlayerSettings.fullScreenMode = FullScreenMode.Windowed;
            PlayerSettings.defaultScreenWidth = 320;
            PlayerSettings.defaultScreenHeight = 180;
            PlayerSettings.usePlayerLog = true;
            PlayerSettings.colorSpace = ColorSpace.Gamma;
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

        // A clip on the child "Body" (not the root, so no root motion or Timeline offsets apply) of Body.x.
        static AnimationClip Clip(string name, float length, float from, float to)
        {
            var clip = new AnimationClip { name = name };
            var curve = AnimationCurve.Linear(0f, from, length, to);
            clip.SetCurve("Body", typeof(Transform), "m_LocalPosition.x", curve);
            return clip;
        }

        static void Save(Object asset, string file)
        {
            string path = Gen + "/" + file;
            AssetDatabase.DeleteAsset(path);
            AssetDatabase.CreateAsset(asset, path);
        }

        static AnimatorController Controller()
        {
            AnimationClip still = Clip("Still", 1f, 5f, 5f);
            AnimationClip pulse = Clip("Pulse", 1f, 0f, 1f);
            var active = new AnimationCurve(new Keyframe(0f, 1f), new Keyframe(0.1f, 0f), new Keyframe(1f, 0f));
            for (int i = 0; i < active.length; i++)
            {
                AnimationUtility.SetKeyLeftTangentMode(active, i, AnimationUtility.TangentMode.Constant);
                AnimationUtility.SetKeyRightTangentMode(active, i, AnimationUtility.TangentMode.Constant);
            }
            pulse.SetCurve("Flag", typeof(GameObject), "m_IsActive", active);
            AnimationUtility.SetAnimationEvents(pulse, new[]
            {
                new AnimationEvent { time = 0f, functionName = "OnEvent", intParameter = 1 },
                new AnimationEvent { time = 0.5f, functionName = "OnEvent", intParameter = 2 },
            });
            AnimationClip other = Clip("Other", 0.5f, 10f, 20f);
            Save(still, "Still.anim");
            Save(pulse, "Pulse.anim");
            Save(other, "Other.anim");

            string path = Gen + "/Probe.controller";
            AssetDatabase.DeleteAsset(path);
            AnimatorController c = AnimatorController.CreateAnimatorControllerAtPath(path);
            AnimatorStateMachine sm = c.layers[0].stateMachine;
            AnimatorState idle = sm.AddState("Idle");
            idle.motion = still;
            sm.AddState("Move").motion = pulse;
            sm.AddState("Other").motion = other;
            sm.defaultState = idle;
            return c;
        }

        // The anim-event-coroutine probe's controller: one looping 1 s state whose clip sends "Beat" (a coroutine) at
        // t = 0.25.
        static AnimatorController BeatController()
        {
            AnimationClip beat = Clip("Beat", 1f, 0f, 0f);
            AnimationClipSettings settings = AnimationUtility.GetAnimationClipSettings(beat);
            settings.loopTime = true;
            AnimationUtility.SetAnimationClipSettings(beat, settings);
            AnimationUtility.SetAnimationEvents(beat, new[]
            {
                new AnimationEvent { time = 0.25f, functionName = "Beat", intParameter = 3 },
            });
            Save(beat, "Beat.anim");
            string path = Gen + "/Beat.controller";
            AssetDatabase.DeleteAsset(path);
            AnimatorController c = AnimatorController.CreateAnimatorControllerAtPath(path);
            AnimatorStateMachine sm = c.layers[0].stateMachine;
            AnimatorState s = sm.AddState("Beat");
            s.motion = beat;
            sm.defaultState = s;
            return c;
        }

        static TimelineAsset Timeline(string name, AnimationClip clip)
        {
            var t = ScriptableObject.CreateInstance<TimelineAsset>();
            t.name = name;
            Save(t, name + ".playable");
            AnimationTrack track = t.CreateTrack<AnimationTrack>(null, "Body");
            TimelineClip c = track.CreateClip(clip);
            c.start = 0;
            c.duration = clip.length;
            EditorUtility.SetDirty(t);
            return t;
        }

        static GameObject Child(Transform parent, string name)
        {
            var go = new GameObject(name);
            go.transform.SetParent(parent, false);
            return go;
        }

        static GameObject Tagged(Transform parent, string name, string id)
        {
            GameObject go = Child(parent, name);
            go.AddComponent<FindTag>().id = id;
            return go;
        }

        // Probes/<name>, inactive until the Runner picks it.
        static GameObject ProbeRoot(Transform probes, string name)
        {
            GameObject go = Child(probes, name);
            go.SetActive(false);
            return go;
        }

        static Animator Actor(Transform parent, string name, RuntimeAnimatorController controller, out Transform body)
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

        static PlayableDirector Director(GameObject go, TimelineAsset t, Animator bound, bool playOnAwake,
                                         DirectorWrapMode wrap)
        {
            PlayableDirector d = go.AddComponent<PlayableDirector>();
            d.playableAsset = t;
            d.playOnAwake = playOnAwake;
            d.extrapolationMode = wrap;
            d.timeUpdateMode = DirectorUpdateMode.GameTime;
            foreach (PlayableBinding b in t.outputs)
                d.SetGenericBinding(b.sourceObject, bound);
            return d;
        }

        // The visibility probe's "animation" case: the SpriteRenderer's m_Enabled on from 0 to 0.1 s, off to 0.2 s, then on
        // again (constant keys), on the GameObject the Animator is on.
        static AnimatorController BlinkController()
        {
            var clip = new AnimationClip { name = "Blink" };
            var curve = new AnimationCurve(new Keyframe(0f, 1f), new Keyframe(0.1f, 0f), new Keyframe(0.2f, 1f),
                                           new Keyframe(0.5f, 1f));
            for (int i = 0; i < curve.length; i++)
            {
                AnimationUtility.SetKeyLeftTangentMode(curve, i, AnimationUtility.TangentMode.Constant);
                AnimationUtility.SetKeyRightTangentMode(curve, i, AnimationUtility.TangentMode.Constant);
            }
            clip.SetCurve("", typeof(SpriteRenderer), "m_Enabled", curve);
            Save(clip, "Blink.anim");
            string path = Gen + "/Blink.controller";
            AssetDatabase.DeleteAsset(path);
            AnimatorController c = AnimatorController.CreateAnimatorControllerAtPath(path);
            c.layers[0].stateMachine.AddState("Blink").motion = clip;
            return c;
        }

        // The merge probe's second scene (MergeProbe.cs): one root, ExtraRoot, with the ticker.
        static string MakeExtraScene()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            new GameObject("ExtraRoot").AddComponent<MergeTicker>();
            string path = Gen + "/ConformanceExtra.unity";
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }

        // ---- the start-order probe (StartOrderProbe.cs) ----

        static void Log<T>(GameObject go, bool initial) where T : StartOrderLog
        {
            go.AddComponent<T>().initialScene = initial;
        }

        static GameObject Node(Transform parent, string name)
        {
            return parent != null ? Child(parent, name) : new GameObject(name);
        }

        // Scripts keyed by their place in a tree (h0, h1, ..., depth first, components in order), for their clones.
        static int KeyByHierarchy(Transform t, int next)
        {
            foreach (StartOrderLog log in t.GetComponents<StartOrderLog>())
            {
                log.tree = "h" + next++;
                if (string.IsNullOrEmpty(log.key)) log.key = log.tree;
            }
            foreach (Transform c in t) next = KeyByHierarchy(c, next);
            return next;
        }

        // A root with two scripts (A, B), children c2 [A] and c1 [B] (c1 made first, c2 moved before it), and c1's
        // child g [A].
        static GameObject s_orderPrefab;
        static GameObject OrderPrefab()
        {
            if (s_orderPrefab != null) return s_orderPrefab;
            var root = new GameObject("OrderPrefab");
            Log<StartOrderA>(root, false);
            Log<StartOrderB>(root, false);
            GameObject c1 = Child(root.transform, "c1");
            Log<StartOrderB>(c1, false);
            Log<StartOrderA>(Child(c1.transform, "g"), false);
            GameObject c2 = Child(root.transform, "c2");
            Log<StartOrderA>(c2, false);
            c2.transform.SetSiblingIndex(0);
            KeyByHierarchy(root.transform, 0);
            string path = Gen + "/OrderPrefab.prefab";
            AssetDatabase.DeleteAsset(path);
            s_orderPrefab = PrefabUtility.SaveAsPrefabAsset(root, path);
            Object.DestroyImmediate(root);
            return s_orderPrefab;
        }

        static GameObject OrderInstance(Transform parent, string name, bool initial)
        {
            var go = (GameObject)(parent != null ? PrefabUtility.InstantiatePrefab(OrderPrefab(), parent)
                                                 : PrefabUtility.InstantiatePrefab(OrderPrefab()));
            go.name = name;
            foreach (StartOrderLog log in go.GetComponentsInChildren<StartOrderLog>(true))
            {
                log.initialScene = initial;
                PrefabUtility.RecordPrefabInstancePropertyModifications(log);
            }
            return go;
        }

        // The tree every start-order case wakes, made in an order that differs from the hierarchy's:
        //   R3 [-]       c1 [B]                                   (made third, moved first)
        //   P2           (a prefab instance, made last, moved second)
        //   R1 [A]       c2 [A] (made second, moved first), c1 [B, A] with g [A], c3 [A]
        //   R2 [B, A, A] c1 [A]
        //   P1           (a prefab instance)
        // Under `parent`, or at the root of the open scene.
        static void OrderTree(Transform parent, bool initial)
        {
            GameObject r1 = Node(parent, "R1");
            Log<StartOrderA>(r1, initial);
            GameObject c1 = Child(r1.transform, "c1");
            Log<StartOrderB>(c1, initial);
            Log<StartOrderA>(c1, initial);
            Log<StartOrderA>(Child(c1.transform, "g"), initial);
            GameObject c2 = Child(r1.transform, "c2");
            Log<StartOrderA>(c2, initial);
            c2.transform.SetSiblingIndex(0);
            Log<StartOrderA>(Child(r1.transform, "c3"), initial);

            GameObject r2 = Node(parent, "R2");
            Log<StartOrderB>(r2, initial);
            Log<StartOrderA>(r2, initial);
            Log<StartOrderA>(r2, initial);
            Log<StartOrderA>(Child(r2.transform, "c1"), initial);

            GameObject r3 = Node(parent, "R3");
            Log<StartOrderB>(Child(r3.transform, "c1"), initial);
            int first = r1.transform.GetSiblingIndex();
            r3.transform.SetSiblingIndex(first);

            OrderInstance(parent, "P1", initial);
            OrderInstance(parent, "P2", initial).transform.SetSiblingIndex(first + 1);
            if (parent != null) KeyByHierarchy(parent, 0);
        }

        // The file ID a script is written under in the player (the build writes a scene's objects in file ID order):
        // its own, or for a prefab instance's, the instance's and the prefab object's combined.
        static long FileId(Object o)
        {
            GlobalObjectId id = GlobalObjectId.GetGlobalObjectIdSlow(o);
            long obj = (long)id.targetObjectId, prefab = (long)id.targetPrefabId;
            return prefab != 0 ? (obj ^ prefab) & long.MaxValue : obj;
        }

        // A saved scene's scripts keyed by their rank in its file (f00, f01, ...) within their group, the group as
        // StartOrderLog reads it. The editor gives new objects random file IDs, so the hierarchy maps to another order
        // on every build; the keys don't change. Saves the scene again (the file IDs stay).
        static void KeyByFile(UnityEngine.SceneManagement.Scene scene, string path)
        {
            var groups = new System.Collections.Generic.Dictionary<string,
                System.Collections.Generic.List<System.Collections.Generic.KeyValuePair<long, StartOrderLog>>>();
            foreach (GameObject root in scene.GetRootGameObjects())
                foreach (StartOrderLog log in root.GetComponentsInChildren<StartOrderLog>(true))
                {
                    string group = "scene";
                    for (Transform t = log.transform; t.parent != null; t = t.parent)
                        if (t.parent.GetComponent<StartOrderProbe>() != null) { group = t.name; break; }
                    if (!groups.ContainsKey(group))
                        groups[group] = new System.Collections.Generic.List<
                            System.Collections.Generic.KeyValuePair<long, StartOrderLog>>();
                    long id = FileId(log);
                    if (id == 0) throw new System.Exception("no file ID for a start-order script in " + path);
                    groups[group].Add(new System.Collections.Generic.KeyValuePair<long, StartOrderLog>(id, log));
                }
            foreach (var g in groups.Values)
            {
                g.Sort((x, y) => x.Key.CompareTo(y.Key));
                for (int i = 0; i < g.Count; i++)
                {
                    g[i].Value.key = "f" + i.ToString("D2");
                    if (string.IsNullOrEmpty(g[i].Value.tree)) g[i].Value.tree = g[i].Value.key;
                    if (PrefabUtility.IsPartOfPrefabInstance(g[i].Value))
                        PrefabUtility.RecordPrefabInstancePropertyModifications(g[i].Value);
                    else
                        EditorUtility.SetDirty(g[i].Value);
                }
            }
            EditorSceneManager.MarkSceneDirty(scene);
            EditorSceneManager.SaveScene(scene, path);
        }

        // The start-order probe's own scene, loaded by its load and additive cases.
        static string MakeStartOrderScene()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            OrderTree(null, false);
            string path = Gen + "/StartOrder.unity";
            EditorSceneManager.SaveScene(scene, path);
            KeyByFile(scene, path);
            return path;
        }

        static string MakeScene()
        {
            if (!AssetDatabase.IsValidFolder(Gen)) AssetDatabase.CreateFolder("Assets", "Generated");
            OrderPrefab();
            AnimatorController controller = Controller();
            AnimationClip slide = Clip("Slide", 1f, 0f, 2f);
            Save(slide, "Slide.anim");
            // 59/60 s: a timeline whose end isn't on the 0.02 s frame grid (the frame crossing it overshoots).
            AnimationClip slideOdd = Clip("SlideOdd", 59f / 60f, 0f, 2f);
            Save(slideOdd, "SlideOdd.anim");

            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            GameObject cam = new GameObject("Camera");
            cam.AddComponent<Camera>().clearFlags = CameraClearFlags.SolidColor;
            Transform probes = new GameObject("Probes").transform;
            GameObject runner = new GameObject("Runner");
            runner.AddComponent<Runner>().probes = probes;

            ProbeRoot(probes, "time").AddComponent<TimeProbe>();
            ProbeRoot(probes, "float").AddComponent<FloatProbe>();
            ProbeRoot(probes, "random").AddComponent<RandomProbe>();
            ProbeRoot(probes, "physics2d").AddComponent<Physics2DProbe>();
            ProbeRoot(probes, "merge").AddComponent<MergeProbe>();
            ProbeRoot(probes, "coroutine").AddComponent<CoroutineProbe>();
            ProbeRoot(probes, "coroutine-name").AddComponent<CoroutineNameProbe>();
            GameObject messages = ProbeRoot(probes, "message-coroutine");
            GameObject receiver = Child(messages.transform, "Receiver");
            receiver.AddComponent<CoroutineReceiver>();
            messages.AddComponent<MessageCoroutineProbe>().receiver = receiver;
            ProbeRoot(probes, "uivertex").AddComponent<UIVertexStreamProbe>();
            {
                // The "animation" case's object, serialized (an Animator added at run time isn't what a game has):
                // inactive until the case turns it on, its sprite set by the probe.
                GameObject vis = ProbeRoot(probes, "visibility");
                vis.AddComponent<VisibilityProbe>();
                GameObject blink = Child(vis.transform, "Anim");
                blink.SetActive(false);
                blink.AddComponent<SpriteRenderer>();
                blink.AddComponent<Animator>().runtimeAnimatorController = BlinkController();
                blink.AddComponent<VisibilityWatcher>();
            }
            ProbeRoot(probes, "joint").AddComponent<JointProbe>();

            // find: Level/Enemies/Enemy twice, Level/Boss, HUD, an inactive Ghost, Deep under an inactive Off, and Dup
            // twice (one under Level), each candidate marked with a FindTag.
            GameObject find = ProbeRoot(probes, "find");
            FindProbe fp = find.AddComponent<FindProbe>();
            GameObject level = Child(find.transform, "Level");
            GameObject enemies = Child(level.transform, "Enemies");
            fp.enemy1 = Tagged(enemies.transform, "Enemy", "enemy1");
            fp.enemy2 = Tagged(enemies.transform, "Enemy", "enemy2");
            Tagged(level.transform, "Boss", "boss");
            Tagged(find.transform, "HUD", "hud");
            Tagged(find.transform, "Ghost", "ghost").SetActive(false);
            GameObject off = Child(level.transform, "Off");
            Tagged(off.transform, "Deep", "deep");
            off.SetActive(false);
            fp.dup1 = Tagged(find.transform, "Dup", "dup1");
            Tagged(level.transform, "Dup", "dup2");
            ProbeRoot(probes, "typename").AddComponent<TypeNameProbe>();

            GameObject components = ProbeRoot(probes, "components");
            GameObject filters = Child(components.transform, "Filters");
            filters.AddComponent<AudioSource>().playOnAwake = false;
            filters.AddComponent<AudioLowPassFilter>();
            filters.AddComponent<AudioHighPassFilter>().enabled = false;
            components.AddComponent<ComponentsProbe>().target = filters;

            {
                GameObject order = ProbeRoot(probes, "start-order");
                StartOrderProbe sp = order.AddComponent<StartOrderProbe>();
                sp.prefab = OrderPrefab();
                sp.late1 = Child(order.transform, "Late1");
                sp.late2 = Child(order.transform, "Late2");
                sp.late1.SetActive(false);
                sp.late2.SetActive(false);
                OrderTree(sp.late1.transform, false);
                OrderTree(sp.late2.transform, false);
                // The director-play case: a director whose timeline's activation track turns Dummy on from 0 s.
                GameObject cut = Child(order.transform, "Cut");
                GameObject dummy = Child(cut.transform, "Dummy");
                dummy.SetActive(false);
                dummy.AddComponent<StartOrderA>().key = "d";
                var cutTimeline = ScriptableObject.CreateInstance<TimelineAsset>();
                cutTimeline.name = "CutTimeline";
                Save(cutTimeline, "CutTimeline.playable");
                ActivationTrack cutActivation = cutTimeline.CreateTrack<ActivationTrack>(null, "Dummy");
                TimelineClip on = cutActivation.CreateDefaultClip();
                on.start = 0;
                on.duration = 1;
                EditorUtility.SetDirty(cutTimeline);
                PlayableDirector cutDirector = cut.AddComponent<PlayableDirector>();
                cutDirector.playableAsset = cutTimeline;
                cutDirector.playOnAwake = false;
                cutDirector.timeUpdateMode = DirectorUpdateMode.GameTime;
                cutDirector.SetGenericBinding(cutActivation, dummy);
                sp.director = cutDirector;
                sp.inst1 = Child(order.transform, "I1").transform;
                sp.inst2 = Child(order.transform, "I2").transform;
                // The first scene's own tree, at its root: it wakes with the scene in every run, and logs only in the
                // start-order probe's `initial` case.
                OrderTree(null, true);
            }

            GameObject anim = ProbeRoot(probes, "animator");
            Transform body;
            Animator actor = Actor(anim.transform, "Actor", controller, out body);
            actor.gameObject.AddComponent<AnimatorEvents>();
            GameObject flag = Child(actor.transform, "Flag");
            AnimatorProbe ap = anim.AddComponent<AnimatorProbe>();
            ap.actor = actor;
            ap.body = body;
            ap.flag = flag;

            GameObject animEvent = ProbeRoot(probes, "anim-event-coroutine");
            Transform beatBody;
            Animator beat = Actor(animEvent.transform, "Target", BeatController(), out beatBody);
            animEvent.AddComponent<AnimEventCoroutineProbe>().target = beat.gameObject.AddComponent<AnimEventCoroutineTarget>();

            GameObject tl = ProbeRoot(probes, "timeline");
            TimelineProbe tp = tl.AddComponent<TimelineProbe>();
            Animator manual = Actor(tl.transform, "Manual", null, out tp.manualBody);
            Animator auto = Actor(tl.transform, "Auto", null, out tp.autoBody);
            Animator chained = Actor(tl.transform, "Chained", null, out tp.chainedBody);
            tp.manual = Director(manual.gameObject, Timeline("ManualTimeline", slide), manual, false, DirectorWrapMode.Hold);
            tp.auto = Director(auto.gameObject, Timeline("AutoTimeline", slide), auto, true, DirectorWrapMode.None);
            tp.chained = Director(chained.gameObject, Timeline("ChainedTimeline", slide), chained, false,
                                  DirectorWrapMode.None);
            Animator odd = Actor(tl.transform, "Odd", null, out tp.oddBody);
            Animator oddChained = Actor(tl.transform, "OddChained", null, out tp.oddChainedBody);
            tp.odd = Director(odd.gameObject, Timeline("OddTimeline", slideOdd), odd, true, DirectorWrapMode.None);
            tp.oddChained = Director(oddChained.gameObject, Timeline("OddChainedTimeline", slideOdd), oddChained, false,
                                     DirectorWrapMode.None);
            // As odd, plus an ActivationTrack (a child switched on for the first 0.5 s): Unity stops a None timeline
            // with one on the update it reaches its end.
            Animator act = Actor(tl.transform, "Act", null, out tp.actBody);
            Animator actChained = Actor(tl.transform, "ActChained", null, out tp.actChainedBody);
            TimelineAsset actTimeline = Timeline("ActTimeline", slideOdd);
            ActivationTrack activation = actTimeline.CreateTrack<ActivationTrack>(null, "Activation");
            TimelineClip shown = activation.CreateDefaultClip();
            shown.start = 0;
            shown.duration = 0.5;
            EditorUtility.SetDirty(actTimeline);
            tp.act = Director(act.gameObject, actTimeline, act, true, DirectorWrapMode.None);
            tp.act.SetGenericBinding(activation, Child(act.transform, "Shown"));
            tp.actChained = Director(actChained.gameObject, Timeline("ActChainedTimeline", slideOdd), actChained, false,
                                     DirectorWrapMode.None);
            AssetDatabase.SaveAssets();

            string path = Gen + "/Conformance.unity";
            EditorSceneManager.SaveScene(scene, path);
            KeyByFile(scene, path);
            return path;
        }
    }
}
