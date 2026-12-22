// OnTransformChildrenChanged: direct-parent-only notification on SetParent, Instantiate(prefab, parent),
// SetSiblingIndex/SetAsFirstSibling/SetAsLastSibling, DetachChildren, Destroy/DestroyImmediate, and scene unload;
// exact ordering with OnTransformParentChanged and lifecycle callbacks; active/enabled filtering; and live
// horizontal layout rebuild on dynamic child add/remove/reorder.
// Cases (Conf.Case):
//   default  SetParent, Instantiate (active/inactive/pos+rot), sibling order, DetachChildren, Destroy/DestroyImmediate,
//            and live RectTransform horizontal layout rebuild on add/remove/reorder
//   state    disabled MonoBehaviour on active parent, inactive parent (previously awakened and never awakened),
//            active<->inactive SetParent transitions (including inactive OnTransformParentChanged), and scene unload
//   edge     reparenting during OnDisable of DestroyImmediate/Destroy, DetachChildren live reorder/append,
//            component list add/self-remove/remove-other during OnTransformChildrenChanged, and persistent prefab SetParent
using UnityEngine;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("transform-children-changed")]
    public class TransformChildrenChangedProbe : Probe
    {
        public static bool Logging;
        public static int At = -1;
        public static string Phase = "-";
        public static bool UseFrame = true;

        public GameObject prefabAsset;

        public override int Frames { get { return 300; } }

        Transform _gp, _p1, _p2, _c, _gc;
        GameObject _prefabActive, _prefabInactive, _prefabItem;
        Transform _sibA, _sibB, _sibC;
        Transform _d1, _d2, _p3, _p4;
        Transform _tray;

        // state case fields
        Transform _stActParent, _stInactAwakened, _stInactNever, _stChild;
        AsyncOperation _unloadOp;
        bool _sceneLoaded;

        public static void LogEvent(string text)
        {
            if (UseFrame) Conf.Line("M f=" + At + " " + Phase + " " + text);
            else Conf.Line("M " + Phase + " " + text);
        }

        static GameObject MakeNode(string name, Transform parent, string label, bool logLifecycle = false)
        {
            var go = new GameObject(name);
            if (parent != null) go.transform.SetParent(parent, false);
            var w = go.AddComponent<TransformChildrenWatcher>();
            w.label = label;
            w.logLifecycle = logLifecycle;
            return go;
        }

        static TransformChildrenWatcher AddWatcher(GameObject go, string label, bool logLifecycle = false)
        {
            var w = go.AddComponent<TransformChildrenWatcher>();
            w.label = label;
            w.logLifecycle = logLifecycle;
            return w;
        }

        void Do(string what, System.Action action)
        {
            if (UseFrame) Conf.Line("F" + Frame + " " + what);
            else Conf.Line(what);
            Phase = "in";
            action();
            Phase = "after";
        }

        void DumpTray(string tag)
        {
            var sb = new System.Text.StringBuilder();
            sb.Append("tray ").Append(tag).Append(" n=").Append(_tray.childCount);
            for (int i = 0; i < _tray.childCount; i++)
            {
                var rt = (RectTransform)_tray.GetChild(i);
                sb.Append(' ').Append(rt.name).Append('=').Append(Conf.V(rt.anchoredPosition));
            }
            Conf.Line(sb.ToString());
        }

        protected override void Step()
        {
            At = Frame;
            if (_unloadOp == null) Phase = "update";
            if (Conf.Case == "state") StepState();
            else if (Conf.Case == "edge") StepEdge();
            else StepDefault();
        }

        void StepDefault()
        {
            switch (Frame)
            {
                case 0:
                {
                    Logging = false;
                    UseFrame = true;
                    // Build hierarchy quietly: GP -> P1 (two watchers: P1.a, P1.b) -> C -> GC; GP -> P2
                    _gp = MakeNode("GP", transform, "GP").transform;
                    var p1Go = MakeNode("P1", _gp, "P1.a");
                    AddWatcher(p1Go, "P1.b");
                    _p1 = p1Go.transform;
                    _p2 = MakeNode("P2", _gp, "P2").transform;
                    _c = MakeNode("C", _p1, "C", true).transform;
                    _gc = MakeNode("GC", _c, "GC", true).transform;

                    // Prefabs (kept inactive under a hidden holder so they don't interfere)
                    var holder = new GameObject("Prefabs");
                    holder.transform.SetParent(transform, false);
                    holder.SetActive(false);

                    _prefabActive = new GameObject("Proto");
                    _prefabActive.transform.SetParent(holder.transform, false);
                    AddWatcher(_prefabActive, "Proto", true);
                    var protoChild = new GameObject("ProtoChild");
                    protoChild.transform.SetParent(_prefabActive.transform, false);
                    AddWatcher(protoChild, "ProtoChild", true);

                    _prefabInactive = new GameObject("ProtoOff");
                    _prefabInactive.transform.SetParent(holder.transform, false);
                    _prefabInactive.SetActive(false);
                    AddWatcher(_prefabInactive, "ProtoOff", true);

                    // UI layout tray under an overlay canvas
                    var canvasGo = new GameObject("LayoutCanvas", typeof(RectTransform));
                    canvasGo.transform.SetParent(transform, false);
                    canvasGo.AddComponent<Canvas>().renderMode = RenderMode.ScreenSpaceOverlay;
                    var trayGo = new GameObject("Tray", typeof(RectTransform));
                    trayGo.transform.SetParent(canvasGo.transform, false);
                    trayGo.AddComponent<TransformChildrenLayout>();
                    _tray = trayGo.transform;

                    _prefabItem = new GameObject("Item", typeof(RectTransform));
                    _prefabItem.transform.SetParent(holder.transform, false);
                    ((RectTransform)_prefabItem.transform).anchoredPosition = new Vector2(-99f, -99f);
                    return;
                }
                case 1:
                    Logging = true;
                    Do("SetParent P1->P2", () => _c.SetParent(_p2, false));
                    break;
                case 2:
                    Do("SetParent same P2->P2", () => _c.SetParent(_p2, false));
                    break;
                case 3:
                    Do("SetParent P2->null", () => _c.SetParent(null, false));
                    break;
                case 4:
                    Do("SetParent null->P1", () => _c.SetParent(_p1, false));
                    break;
                case 5:
                    Do("Instantiate active under P1", () =>
                    {
                        var inst = Instantiate(_prefabActive, _p1);
                        inst.name = "Inst1";
                    });
                    break;
                case 6:
                    Do("Instantiate pos/rot under P2", () =>
                    {
                        var inst = Instantiate(_prefabActive, Vector3.zero, Quaternion.identity, _p2);
                        inst.name = "Inst2";
                    });
                    break;
                case 7:
                    Do("Instantiate inactive under P2", () =>
                    {
                        var inst = Instantiate(_prefabInactive, _p2);
                        inst.name = "InstOff";
                    });
                    break;
                case 8:
                {
                    // Setup sibling test container silently
                    Logging = false;
                    var sibP = MakeNode("SibP", transform, "SibP").transform;
                    _sibA = MakeNode("A", sibP, "A").transform;
                    _sibB = MakeNode("B", sibP, "B").transform;
                    _sibC = MakeNode("C", sibP, "C").transform;
                    Logging = true;
                    Do("SetSiblingIndex C->0", () => _sibC.SetSiblingIndex(0));
                    Do("SetSiblingIndex C->0 noop", () => _sibC.SetSiblingIndex(0));
                    Do("SetSiblingIndex C->-1 noop", () => _sibC.SetSiblingIndex(-1));
                    Do("SetSiblingIndex C->99", () => _sibC.SetSiblingIndex(99));
                    Do("SetAsLastSibling C noop", () => _sibC.SetAsLastSibling());
                    Do("SetAsFirstSibling C", () => _sibC.SetAsFirstSibling());
                    Do("SetAsFirstSibling C noop", () => _sibC.SetAsFirstSibling());
                    Do("SetAsLastSibling B noop", () => _sibB.SetAsLastSibling());
                    Do("SetAsLastSibling A", () => _sibA.SetAsLastSibling());
                    break;
                }
                case 9:
                {
                    Logging = false;
                    var detP = MakeNode("DetP", transform, "DetP").transform;
                    MakeNode("D1", detP, "D1");
                    MakeNode("D2", detP, "D2");
                    MakeNode("D3", detP, "D3");
                    Logging = true;
                    Do("DetachChildren 3", () => detP.DetachChildren());
                    Do("DetachChildren 0 noop", () => detP.DetachChildren());
                    // Clean up detached roots
                    Logging = false;
                    Destroy(GameObject.Find("D1"));
                    Destroy(GameObject.Find("D2"));
                    Destroy(GameObject.Find("D3"));
                    Logging = true;
                    break;
                }
                case 10:
                {
                    Logging = false;
                    var dp = MakeNode("DesP", transform, "DesP").transform;
                    _d1 = MakeNode("DesImm", dp, "DesImm", true).transform;
                    MakeNode("DesImmGC", _d1, "DesImmGC", false);
                    _d2 = MakeNode("DesDef", dp, "DesDef", true).transform;
                    MakeNode("DesDefGC", _d2, "DesDefGC", false);

                    _p3 = MakeNode("SubImmP", transform, "SubImmP", true).transform;
                    MakeNode("SubImmC", _p3, "SubImmC", false);

                    _p4 = MakeNode("SubDefP", transform, "SubDefP", true).transform;
                    MakeNode("SubDefC", _p4, "SubDefC", false);
                    Logging = true;

                    Do("DestroyImmediate child subtree", () => DestroyImmediate(_d1.gameObject));
                    Do("DestroyImmediate entire parent+child", () => DestroyImmediate(_p3.gameObject));
                    break;
                }
                case 11:
                    Do("Destroy deferred child subtree", () => Destroy(_d2.gameObject));
                    break;
                case 12:
                    Conf.Line("F" + Frame + " after deferred child destroy");
                    Do("Destroy deferred entire parent+child", () => Destroy(_p4.gameObject));
                    break;
                case 13:
                    Conf.Line("F" + Frame + " after deferred subtree destroy");
                    Logging = false;
                    // Live horizontal layout test
                    var i1 = Instantiate(_prefabItem, _tray);
                    i1.name = "I1";
                    Canvas.ForceUpdateCanvases();
                    DumpTray("add1");
                    var i2 = Instantiate(_prefabItem, _tray);
                    i2.name = "I2";
                    Canvas.ForceUpdateCanvases();
                    DumpTray("add2");
                    Destroy(i1);
                    break;
                case 14:
                    Canvas.ForceUpdateCanvases();
                    DumpTray("after_remove1");
                    var i3 = Instantiate(_prefabItem, _tray);
                    i3.name = "I3";
                    Canvas.ForceUpdateCanvases();
                    DumpTray("add3");
                    i3.transform.SetAsFirstSibling();
                    Canvas.ForceUpdateCanvases();
                    DumpTray("reorder_i3_first");
                    Finish();
                    break;
            }
        }

        void StepState()
        {
            switch (Frame)
            {
                case 0:
                {
                    Logging = false;
                    UseFrame = true;
                    // Active parent with enabled watcher + disabled watcher
                    var actGo = MakeNode("ActP", transform, "ActP.on");
                    var offW = AddWatcher(actGo, "ActP.off");
                    offW.enabled = false;
                    _stActParent = actGo.transform;

                    // Inactive parent that WAS awakened before deactivation
                    var inactAw = MakeNode("InactAw", transform, "InactAw");
                    inactAw.SetActive(false);
                    _stInactAwakened = inactAw.transform;

                    // Inactive parent that NEVER awakened
                    var inactNv = new GameObject("InactNv");
                    inactNv.SetActive(false);
                    inactNv.transform.SetParent(transform, false);
                    AddWatcher(inactNv, "InactNv");
                    _stInactNever = inactNv.transform;

                    var stChildGo = MakeNode("StChild", null, "StChild", true);
                    _stChild = stChildGo.transform;
                    // Inactive, never-awakened child under StChild verifies OnTransformParentChanged reaches it too.
                    var stSub = new GameObject("StSub");
                    stSub.SetActive(false);
                    stSub.transform.SetParent(_stChild, false);
                    AddWatcher(stSub, "StSub", false);
                    return;
                }
                case 1:
                    Logging = true;
                    Do("SetParent null->ActP (on+off watchers)", () => _stChild.SetParent(_stActParent, false));
                    break;
                case 2:
                    Do("SetParent ActP->InactAw", () => _stChild.SetParent(_stInactAwakened, false));
                    break;
                case 3:
                    Do("SetParent InactAw->InactNv", () => _stChild.SetParent(_stInactNever, false));
                    break;
                case 4:
                    Do("SetParent InactNv->ActP", () => _stChild.SetParent(_stActParent, false));
                    break;
                case 5:
                    Do("Reorder on InactAw", () =>
                    {
                        var a = new GameObject("IA");
                        var b = new GameObject("IB");
                        a.transform.SetParent(_stInactAwakened, false);
                        b.transform.SetParent(_stInactAwakened, false);
                        b.transform.SetAsFirstSibling();
                    });
                    break;
                case 6:
                    // Clean up loose child before scene test
                    Logging = false;
                    UseFrame = false;
                    Phase = "scene-load";
                    SceneManager.LoadScene("TransformChildrenScene", LoadSceneMode.Additive);
                    _sceneLoaded = true;
                    break;
                case 7:
                    if (_sceneLoaded)
                    {
                        Logging = true;
                        Phase = "scene-unload";
                        Conf.Line("unload TransformChildrenScene");
                        _unloadOp = SceneManager.UnloadSceneAsync(SceneManager.GetSceneByName("TransformChildrenScene"));
                    }
                    break;
                default:
                    if (_unloadOp != null && _unloadOp.isDone)
                    {
                        Conf.Line("unload done");
                        Logging = false;
                        Finish();
                    }
                    break;
            }
        }

        Transform _edgeX2, _edgeDescX, _edgeDescB;

        static TransformChildrenMutator AddMutator(GameObject go, string label, string mode, Transform target = null,
                                                   Component targetComp = null)
        {
            var m = go.AddComponent<TransformChildrenMutator>();
            m.label = label;
            m.mode = mode;
            m.target = target;
            m.targetComp = targetComp;
            return m;
        }

        void StepEdge()
        {
            switch (Frame)
            {
                case 0:
                    Logging = false;
                    UseFrame = true;
                    return;
                case 1:
                {
                    // Reparent during OnDisable of deferred Destroy(X): full notifications then final unlink on B2.
                    Logging = false;
                    var a = MakeNode("A2", transform, "A2").transform;
                    var b = MakeNode("B2", transform, "B2").transform;
                    var xGo = new GameObject("X2");
                    xGo.transform.SetParent(a, false);
                    AddMutator(xGo, "X2", "reparent-on-disable", b);
                    _edgeX2 = xGo.transform;
                    Logging = true;
                    Do("Destroy deferred OnDisable reparent A2->B2", () => Destroy(_edgeX2.gameObject));
                    break;
                }
                case 2:
                {
                    Conf.Line("F" + Frame + " after deferred OnDisable reparent destroy");
                    // DetachChildren live reorder (move Z to index 0 on first callback -> X, Z, Y)
                    Logging = false;
                    var pGo = new GameObject("DetReP");
                    pGo.transform.SetParent(transform, false);
                    var x = MakeNode("RX", pGo.transform, "RX").transform;
                    var y = MakeNode("RY", pGo.transform, "RY").transform;
                    var z = MakeNode("RZ", pGo.transform, "RZ").transform;
                    AddMutator(pGo, "DetReP", "detach-reorder", z);
                    Logging = true;
                    Do("DetachChildren live reorder", () => pGo.transform.DetachChildren());
                    Logging = false;
                    Destroy(x.gameObject);
                    Destroy(y.gameObject);
                    Destroy(z.gameObject);
                    Logging = true;
                    break;
                }
                case 3:
                {
                    // DetachChildren live append (append B on first callback -> X, Y, Z, B)
                    Logging = false;
                    var pGo = new GameObject("DetAppP");
                    pGo.transform.SetParent(transform, false);
                    var x = MakeNode("AX", pGo.transform, "AX").transform;
                    var y = MakeNode("AY", pGo.transform, "AY").transform;
                    var z = MakeNode("AZ", pGo.transform, "AZ").transform;
                    var extra = MakeNode("AB", transform, "AB").transform;
                    AddMutator(pGo, "DetAppP", "detach-append", extra);
                    Logging = true;
                    Do("DetachChildren live append", () => pGo.transform.DetachChildren());
                    Conf.Line("F" + Frame + " DetAppP remaining=" + pGo.transform.childCount);
                    Logging = false;
                    Destroy(x.gameObject);
                    Destroy(y.gameObject);
                    Destroy(z.gameObject);
                    Destroy(extra.gameObject);
                    Logging = true;
                    break;
                }
                case 4:
                {
                    // Listener adds another listener during OnTransformChildrenChanged
                    Logging = false;
                    var pGo = new GameObject("CompAddP");
                    pGo.transform.SetParent(transform, false);
                    AddMutator(pGo, "M1", "comp-add");
                    var c = new GameObject("CAdd");
                    Logging = true;
                    Do("Comp add during OnTransformChildrenChanged", () => c.transform.SetParent(pGo.transform, false));
                    break;
                }
                case 5:
                {
                    // Listener destroys itself during OnTransformChildrenChanged ([S1,S2,S3] -> S1, S3)
                    Logging = false;
                    var pGo = new GameObject("CompSelfP");
                    pGo.transform.SetParent(transform, false);
                    AddMutator(pGo, "S1", "comp-self-remove");
                    AddMutator(pGo, "S2", "log");
                    AddMutator(pGo, "S3", "log");
                    var c = new GameObject("CSelf");
                    Logging = true;
                    Do("Comp self-remove during OnTransformChildrenChanged", () => c.transform.SetParent(pGo.transform, false));
                    break;
                }
                case 6:
                {
                    // Listener destroys later sibling component during OnTransformChildrenChanged
                    Logging = false;
                    var pGo = new GameObject("CompOtherP");
                    pGo.transform.SetParent(transform, false);
                    var r1 = AddMutator(pGo, "R1", "comp-remove-other");
                    var r2 = AddMutator(pGo, "R2", "log");
                    AddMutator(pGo, "R3", "log");
                    r1.targetComp = r2;
                    var c = new GameObject("COther");
                    Logging = true;
                    Do("Comp remove-other during OnTransformChildrenChanged", () => c.transform.SetParent(pGo.transform, false));
                    break;
                }
                case 7:
                {
                    // Deferred Destroy(R) on A -> R -> X where X.OnDisable reparents X to B: allowed, X survives under B.
                    Logging = false;
                    var a = MakeNode("DescA", transform, "DescA").transform;
                    var r = MakeNode("DescR", a, "DescR", true).transform;
                    var b = MakeNode("DescB", transform, "DescB").transform;
                    var xGo = new GameObject("DescX");
                    xGo.transform.SetParent(r, false);
                    AddMutator(xGo, "DescX", "reparent-on-disable", b);
                    _edgeDescX = xGo.transform;
                    _edgeDescB = b;
                    Logging = true;
                    Do("Destroy deferred parent DescR with child DescX.OnDisable->DescB", () => Destroy(r.gameObject));
                    break;
                }
                case 8:
                {
                    Conf.Line("F" + Frame + " DescX alive=" + Conf.B(_edgeDescX != null) +
                              " parent=" + (_edgeDescX != null && _edgeDescX.parent != null ? _edgeDescX.parent.name : "null") +
                              " DescB.n=" + _edgeDescB.childCount);
                    // DetachChildren single child reattaching once during OnTransformChildrenChanged -> finishes with 0.
                    Logging = false;
                    var pGo = new GameObject("DetOnceP");
                    pGo.transform.SetParent(transform, false);
                    var lone = MakeNode("Lone", pGo.transform, "Lone").transform;
                    AddMutator(pGo, "DetOnceP", "detach-reattach-once", lone);
                    Logging = true;
                    Do("DetachChildren single child reattach once", () => pGo.transform.DetachChildren());
                    Conf.Line("F" + Frame + " DetOnceP remaining=" + pGo.transform.childCount);
                    Logging = false;
                    Destroy(lone.gameObject);
                    Logging = true;
                    break;
                }
                case 9:
                {
                    // SetParent into and out of a persistent prefab asset
                    Logging = false;
                    var sceneParent = MakeNode("SceneHolder", transform, "SceneHolder").transform;
                    var sceneChild = MakeNode("SceneChild", sceneParent, "SceneChild").transform;
                    Transform prefabChild = prefabAsset.transform.GetChild(0);
                    Logging = true;
                    Do("SetParent sceneChild->prefab", () => sceneChild.SetParent(prefabAsset.transform, false));
                    Do("SetParent prefabChild->sceneParent", () => prefabChild.SetParent(sceneParent, false));
                    Logging = false;
                    // Restore prefab hierarchy cleanly
                    sceneChild.SetParent(sceneParent, false);
                    prefabChild.SetParent(prefabAsset.transform, false);
                    Finish();
                    break;
                }
            }
        }
    }
}
