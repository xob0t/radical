// The start-order probe (StartOrderProbe.cs): the same tree of logging scripts at the main scene's root (the `initial`
// case), in a scene of its own (StartOrder, for the load cases), under two inactive objects (Late1, Late2) and as a
// prefab; plus a director whose timeline's activation track turns an object on, and an Animator whose
// AnimationEvent does.
using System.Collections.Generic;
using UnityEditor;
using UnityEditor.Animations;
using UnityEditor.SceneManagement;
using UnityEngine;
using UnityEngine.Playables;
using UnityEngine.Timeline;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class StartOrderSetup
    {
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
        [MainSceneSaved]
        static void KeyByFile(UnityEngine.SceneManagement.Scene scene, string path)
        {
            var groups = new Dictionary<string, List<KeyValuePair<long, StartOrderLog>>>();
            foreach (GameObject root in scene.GetRootGameObjects())
                foreach (StartOrderLog log in root.GetComponentsInChildren<StartOrderLog>(true))
                {
                    string group = "scene";
                    for (Transform t = log.transform; t.parent != null; t = t.parent)
                        if (t.parent.GetComponent<StartOrderProbe>() != null) { group = t.name; break; }
                    if (!groups.ContainsKey(group))
                        groups[group] = new List<KeyValuePair<long, StartOrderLog>>();
                    long id = FileId(log);
                    if (id == 0) throw new System.Exception("no file ID for a start-order script in " + path);
                    groups[group].Add(new KeyValuePair<long, StartOrderLog>(id, log));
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
        [ConformanceScene]
        static string MakeStartOrderScene()
        {
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            OrderTree(null, false);
            string path = Gen + "/StartOrder.unity";
            EditorSceneManager.SaveScene(scene, path);
            KeyByFile(scene, path);
            return path;
        }

        [ProbeSetup]
        static void Setup(StartOrderProbe sp)
        {
            Transform order = sp.transform;
            sp.prefab = OrderPrefab();
            sp.late1 = Child(order, "Late1");
            sp.late2 = Child(order, "Late2");
            sp.late1.SetActive(false);
            sp.late2.SetActive(false);
            OrderTree(sp.late1.transform, false);
            OrderTree(sp.late2.transform, false);
            // The director-play case: a director whose timeline's activation track turns Dummy on from 0 s.
            GameObject cut = Child(order, "Cut");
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
            // The anim-event case: a disabled Animator whose clip's AnimationEvent at 0.01 s turns Evented on.
            GameObject evented = Child(order, "Evented");
            evented.SetActive(false);
            evented.AddComponent<StartOrderA>().key = "e";
            evented.AddComponent<StartOrderLateLog>();
            AnimationClip eventClip = Clip("ActivateEvent", 1f, 0f, 0f);
            AnimationUtility.SetAnimationEvents(eventClip, new[] { new AnimationEvent { time = 0.01f, functionName = "OnActivate" } });
            Save(eventClip, "ActivateEvent.anim");
            AnimatorController eventCtrl = NewController("ActivateEvent.controller");
            eventCtrl.layers[0].stateMachine.AddState("Play").motion = eventClip;
            Transform eventBody;
            Animator animated = Actor(order, "Animated", eventCtrl, out eventBody);
            animated.gameObject.AddComponent<StartOrderEvent>().target = evented;
            animated.enabled = false;
            sp.animated = animated;
            sp.inst1 = Child(order, "I1").transform;
            sp.inst2 = Child(order, "I2").transform;
            // The first scene's own tree, at its root: it wakes with the scene in every run, and logs only in the
            // start-order probe's `initial` case.
            OrderTree(null, true);
        }
    }
}
