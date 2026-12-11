// The exec-order probe (ExecOrderProbe.cs): the same tree of logging scripts in a scene of its own (ExecOrder, the load
// case), under the inactive object Act and as a prefab; and the script data's execution orders of the classes that have
// one (the Script Execution Order settings: MonoImporter.SetExecutionOrder, which the build writes into the player's
// MonoScripts).
using System;
using System.Collections.Generic;
using UnityEditor;
using UnityEditor.SceneManagement;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;
using Object = UnityEngine.Object;

namespace RadicalConformance
{
    static class ExecOrderSetup
    {
        // Every kind of logging script, in an order unlike their execution orders.
        static readonly Type[] Kinds =
        {
            typeof(ExecOrderPos100), typeof(ExecOrderData), typeof(ExecOrderNone), typeof(ExecOrderNeg200),
            typeof(ExecOrderBoth2), typeof(ExecOrderDerived), typeof(ExecOrderZero), typeof(ExecOrderOverride),
            typeof(ExecOrderDataNeg), typeof(ExecOrderPos100b), typeof(ExecOrderFromAbstract), typeof(ExecOrderBase),
            typeof(ExecOrderBoth),
        };

        // The orders in the script data (Project Settings > Script Execution Order). The probe's own -901 (beside its
        // attribute's -900: the editor reports a class's attribute as its order, so the same value wouldn't be written)
        // puts its lines first whether or not the attribute is read (the enable case checks the Start order of
        // data-ordered scripts alone).
        static readonly Dictionary<Type, int> Data = new Dictionary<Type, int>
        {
            { typeof(ExecOrderProbe), -901 },
            { typeof(ExecOrderData), 30 },
            { typeof(ExecOrderDataNeg), -100 },
            { typeof(ExecOrderBoth), 70 },
            { typeof(ExecOrderBoth2), -150 },
        };

        // The order each kind should run at: the script data's, else its [DefaultExecutionOrder] (inherited).
        static int Expected(Type t)
        {
            if (Data.TryGetValue(t, out int data)) return data;
            var attr = (DefaultExecutionOrder)Attribute.GetCustomAttribute(t, typeof(DefaultExecutionOrder), true);
            return attr != null ? attr.order : 0;
        }

        static void DataOrders()
        {
            foreach (var kv in Data)
            {
                string path = "Assets/Conformance/Probes/" + kv.Key.Name + ".cs";
                MonoScript script = AssetDatabase.LoadAssetAtPath<MonoScript>(path);
                if (script == null) throw new Exception("no MonoScript at " + path);
                if (MonoImporter.GetExecutionOrder(script) != kv.Value) MonoImporter.SetExecutionOrder(script, kv.Value);
                if (MonoImporter.GetExecutionOrder(script) != kv.Value)
                    throw new Exception(kv.Key.Name + ": the execution order didn't take (" +
                                        MonoImporter.GetExecutionOrder(script) + ")");
            }
        }

        // Thirteen objects (roots and children), two scripts each, so every kind is there twice: Kinds[i] and
        // Kinds[i + 5] on the i-th object.
        static GameObject Tree(Transform parent, string name)
        {
            GameObject root = parent != null ? Child(parent, name) : new GameObject(name);
            Transform at = root.transform;
            for (int i = 0; i < Kinds.Length; i++)
            {
                GameObject go = Child(i % 3 == 2 ? at.GetChild(at.childCount - 1) : at, "o" + i);
                go.AddComponent(Kinds[i]);
                go.AddComponent(Kinds[(i + 5) % Kinds.Length]);
            }
            return root;
        }

        // Scripts keyed by their place in a tree (h0, h1, ..., depth first, components in order), for their clones.
        static int KeyByHierarchy(Transform t, int next)
        {
            foreach (ExecOrderLog log in t.GetComponents<ExecOrderLog>())
                log.tree = "h" + next++;
            foreach (Transform c in t) next = KeyByHierarchy(c, next);
            return next;
        }

        static long FileId(Object o)
        {
            GlobalObjectId id = GlobalObjectId.GetGlobalObjectIdSlow(o);
            long obj = (long)id.targetObjectId, prefab = (long)id.targetPrefabId;
            return prefab != 0 ? (obj ^ prefab) & long.MaxValue : obj;
        }

        // The scripts under `root`, keyed by the order their class should have and their rank in the saved scene's file
        // among the scripts of that order (o-50#0, o-50#1, ...): the editor gives new objects random file IDs, so the
        // hierarchy maps to another file order on every build; the keys don't change.
        static void KeyByFile(GameObject root, string what)
        {
            var logs = new List<KeyValuePair<long, ExecOrderLog>>();
            foreach (ExecOrderLog log in root.GetComponentsInChildren<ExecOrderLog>(true))
            {
                long id = FileId(log);
                if (id == 0) throw new Exception("no file ID for an exec-order script in " + what);
                logs.Add(new KeyValuePair<long, ExecOrderLog>(id, log));
            }
            logs.Sort((x, y) => x.Key.CompareTo(y.Key));
            var ranks = new Dictionary<int, int>();
            foreach (var kv in logs)
            {
                int order = Expected(kv.Value.GetType());
                ranks.TryGetValue(order, out int rank);
                ranks[order] = rank + 1;
                kv.Value.key = "o" + order + "#" + rank;
                EditorUtility.SetDirty(kv.Value);
            }
        }

        [ConformanceScene]
        static string MakeExecOrderScene()
        {
            DataOrders();
            var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene, NewSceneMode.Single);
            GameObject root = Tree(null, "ExecOrderRoot");
            string path = Gen + "/ExecOrder.unity";
            EditorSceneManager.SaveScene(scene, path);
            KeyByFile(root, path);
            EditorSceneManager.MarkSceneDirty(scene);
            EditorSceneManager.SaveScene(scene, path);
            return path;
        }

        [MainSceneSaved]
        static void KeyAct(UnityEngine.SceneManagement.Scene scene, string path)
        {
            foreach (GameObject root in scene.GetRootGameObjects())
                foreach (ExecOrderProbe probe in root.GetComponentsInChildren<ExecOrderProbe>(true))
                    KeyByFile(probe.act, path);
            EditorSceneManager.MarkSceneDirty(scene);
            EditorSceneManager.SaveScene(scene, path);
        }

        [ProbeSetup]
        static void Setup(ExecOrderProbe probe)
        {
            DataOrders();
            probe.act = Tree(probe.transform, "Act");
            probe.act.SetActive(false);
            probe.inst = Child(probe.transform, "Inst").transform;
            // The enable case: one disabled script of each kind whose order comes from the script data alone (or wins
            // over its attribute), in the order the probe enables them: none of them in execution order.
            probe.enable = Child(probe.transform, "Enable");
            Type[] enabled = { typeof(ExecOrderNone), typeof(ExecOrderData), typeof(ExecOrderBoth2), typeof(ExecOrderDataNeg),
                               typeof(ExecOrderBoth) };
            probe.enableOrder = new ExecOrderLog[enabled.Length];
            for (int i = 0; i < enabled.Length; i++)
            {
                var log = (ExecOrderLog)probe.enable.AddComponent(enabled[i]);
                log.key = "e" + i;
                log.enabled = false;
                probe.enableOrder[i] = log;
            }
            probe.enable.SetActive(false);
            GameObject prefab = Tree(null, "ExecOrderPrefab");
            KeyByHierarchy(prefab.transform, 0);
            string path = Gen + "/ExecOrderPrefab.prefab";
            AssetDatabase.DeleteAsset(path);
            probe.prefab = PrefabUtility.SaveAsPrefabAsset(prefab, path);
            Object.DestroyImmediate(prefab);
        }
    }
}
