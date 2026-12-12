using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

// The game code a scene cut has to know about (tools/scene-cuts/scene_cuts.py, docs/scene-cuts.md).
//
//   SceneWalkers <dll>... > walkers.tsv
//
// One line per site, six tab-separated columns: kind, assembly, class (full name; a nested class goes by its
// outermost declaring class), method, the API it calls, and what it is called on. Kinds:
//   walk      Transform.GetChild/Find/FindChild/childCount/GetEnumerator (a foreach), a Transform passed to
//             Cast/OfType, GetComponent(s)InChildren with an includeInactive argument that isn't the constant false
//   sibling   Transform.GetSiblingIndex/SetSiblingIndex/SetAsFirstSibling/SetAsLastSibling
//   global    FindObjectsOfType/FindObjectOfType/FindObjectsByType/FindFirstObjectByType/FindAnyObjectByType with
//             inactive objects included (not the constant false or Exclude), Resources.FindObjectsOfTypeAll,
//             Scene.GetRootGameObjects
//   animation what can make other clips act on an Animator or a GameObject: Animator.runtimeAnimatorController
//             set; an AnimatorOverrideController made or changed (set_Item, ApplyOverrides, its controller set);
//             Animation.AddClip/RemoveClip/clip set; AnimationClip.SampleAnimation; a clip, controller or script
//             playable or an animation output made or retargeted, AnimationPlayableUtilities; AddComponent of an
//             Animator, Animation or PlayableDirector, or of a Type
//   binding   what can change which objects a PlayableDirector's tracks act on: SetGenericBinding,
//             SetReferenceValue, ClearReferenceValue, ClearGenericBinding, playableAsset set, Play(asset), RebuildGraph
//   load      code that runs when an object is loaded, inactive or not: a MonoBehaviour (or a [Serializable] or
//             [SerializeReference] object its serialized fields can hold) implementing
//             ISerializationCallbackReceiver, or whose constructor (field initializers, base and nested constructors
//             included) stores a static field, makes a UnityEngine.Object, or calls anything but value types' and
//             the BCL's members and the name-to-id maps
//   type      not a site: a MonoBehaviour class and its base classes (fourth column "-", fifth "Base1;Base2;..."),
//             so rules for a base class cover the classes deriving from it
// A walk, sibling, animation or binding site in a class that isn't a MonoBehaviour (a helper, a ScriptableObject, a
// static class) is reported for every MonoBehaviour whose code can call it (callers, through overrides and interface
// implementations, delegates and compiler-made iterator and lambda classes): class = that MonoBehaviour, method "-",
// API "via <Helper>:<API>", "on" "via" when only the data makes the helper's objects, "via made" when the code
// constructs them too (or constructs objects by name or Type). A site no MonoBehaviour reaches keeps its own class with
// "on" ending "|unowned".
// "on" is what the receiver is: self (this, this.transform, this.gameObject and chains of those), sfield:<name> (a
// serialized field of this class that no code but a constructor writes), field:<name> (any other field), getcomp:<on>
// (GetComponent/InChildren/InParent on that), static:<Type.name>, local, arg, call:<Type.method>, or ?. A binding
// site adds " value=<static type of the bound value>".
static class Walkers
{
    static readonly HashSet<string> WalkTransform = new HashSet<string> { "GetChild", "Find", "FindChild", "get_childCount", "GetEnumerator" };
    static readonly HashSet<string> Sibling = new HashSet<string> { "GetSiblingIndex", "SetSiblingIndex", "SetAsFirstSibling", "SetAsLastSibling" };
    static readonly HashSet<string> GlobalFind = new HashSet<string> {
        "FindObjectsOfType", "FindObjectOfType", "FindObjectsByType", "FindFirstObjectByType", "FindAnyObjectByType" };
    static readonly HashSet<string> GetComp = new HashSet<string> {
        "GetComponent", "GetComponentInChildren", "GetComponentInParent", "GetComponents", "GetComponentsInChildren", "GetComponentsInParent" };
    static readonly HashSet<string> BindingApis = new HashSet<string> {
        "SetGenericBinding", "SetReferenceValue", "ClearReferenceValue", "ClearGenericBinding", "set_playableAsset", "RebuildGraph" };

    static HashSet<string> ScannedNames = new HashSet<string>();
    // By assembly name: the resolver loads its own copy of a module another one references.
    static bool IsScanned(ModuleDefinition m) { return m != null && ScannedNames.Contains(m.Assembly.Name.Name); }
    static readonly Dictionary<MethodDefinition, HashSet<MethodDefinition>> Callers = new Dictionary<MethodDefinition, HashSet<MethodDefinition>>();
    static readonly Dictionary<FieldDefinition, bool> WrittenOutsideCtor = new Dictionary<FieldDefinition, bool>();
    // Classes the code constructs itself (newobj, CreateInstance<T>), and whether it constructs classes by name or Type
    // (Activator, non-generic CreateInstance), which could be any.
    static readonly HashSet<TypeDefinition> Made = new HashSet<TypeDefinition>();
    static bool MadeByReflection;

    static TypeDefinition OuterDef(TypeDefinition t)
    {
        while (t.DeclaringType != null) t = t.DeclaringType;
        return t;
    }

    static string Outer(TypeDefinition t) { return OuterDef(t).FullName; }

    static TypeDefinition Res(TypeReference t)
    {
        try { return t == null ? null : t.Resolve(); } catch { return null; }
    }

    static MethodDefinition Res(MethodReference m)
    {
        try { return m == null ? null : m.Resolve(); } catch { return null; }
    }

    static FieldDefinition Res(FieldReference f)
    {
        try { return f == null ? null : f.Resolve(); } catch { return null; }
    }

    static bool Derives(TypeReference t, string fullName)
    {
        for (int i = 0; t != null && i < 64; i++)
        {
            if (t.FullName == fullName) return true;
            TypeDefinition d = Res(t);
            if (d == null) return false;
            t = d.BaseType;
        }
        return false;
    }

    static bool IsComponent(TypeDefinition t) { return t != null && Derives(t, "UnityEngine.MonoBehaviour"); }

    static List<string> BaseChain(TypeDefinition t)
    {
        var out_ = new List<string>();
        TypeReference b = t.BaseType;
        for (int i = 0; b != null && i < 64; i++)
        {
            TypeDefinition d = Res(b);
            out_.Add(d != null ? d.FullName : b.FullName);
            if (d == null) break;
            b = d.BaseType;
        }
        return out_;
    }

    static Instruction Producer(MethodBody body, Instruction at, int depth)
    {
        var targets = BranchTargets(body);
        int need = depth;
        for (Instruction i = at.Previous; i != null; i = i.Previous)
        {
            int pop, push;
            if (!Effect(i, body.Method, out pop, out push)) return null;
            if (push == 1)
            {
                if (need == 0) return i;
                need--;
            }
            need += pop;
            if (targets.Contains(i)) return null;
        }
        return null;
    }

    static readonly Dictionary<MethodBody, HashSet<Instruction>> TargetCache = new Dictionary<MethodBody, HashSet<Instruction>>();
    static HashSet<Instruction> BranchTargets(MethodBody body)
    {
        HashSet<Instruction> s;
        if (TargetCache.TryGetValue(body, out s)) return s;
        s = new HashSet<Instruction>();
        foreach (Instruction i in body.Instructions)
        {
            var one = i.Operand as Instruction;
            if (one != null) s.Add(one);
            var many = i.Operand as Instruction[];
            if (many != null) foreach (Instruction x in many) s.Add(x);
        }
        foreach (ExceptionHandler h in body.ExceptionHandlers)
        {
            if (h.HandlerStart != null) s.Add(h.HandlerStart);
            if (h.FilterStart != null) s.Add(h.FilterStart);
        }
        TargetCache[body] = s;
        return s;
    }

    static bool Effect(Instruction i, MethodDefinition m, out int pop, out int push)
    {
        pop = 0; push = 0;
        OpCode op = i.OpCode;
        if (op.FlowControl == FlowControl.Branch || op.FlowControl == FlowControl.Cond_Branch ||
            op.FlowControl == FlowControl.Return || op.FlowControl == FlowControl.Throw) return false;
        if (op.Code == Code.Call || op.Code == Code.Callvirt || op.Code == Code.Newobj)
        {
            var mr = (MethodReference)i.Operand;
            pop = mr.Parameters.Count + (mr.HasThis && op.Code != Code.Newobj ? 1 : 0);
            push = op.Code == Code.Newobj || mr.ReturnType.MetadataType != MetadataType.Void ? 1 : 0;
            return true;
        }
        if (op.Code == Code.Calli) return false;
        switch (op.StackBehaviourPop)
        {
            case StackBehaviour.Pop0: pop = 0; break;
            case StackBehaviour.Pop1: case StackBehaviour.Popi: case StackBehaviour.Popref: pop = 1; break;
            case StackBehaviour.Pop1_pop1: case StackBehaviour.Popi_pop1: case StackBehaviour.Popi_popi:
            case StackBehaviour.Popi_popi8: case StackBehaviour.Popi_popr4: case StackBehaviour.Popi_popr8:
            case StackBehaviour.Popref_pop1: case StackBehaviour.Popref_popi: pop = 2; break;
            case StackBehaviour.Popi_popi_popi: case StackBehaviour.Popref_popi_popi: case StackBehaviour.Popref_popi_popi8:
            case StackBehaviour.Popref_popi_popr4: case StackBehaviour.Popref_popi_popr8: case StackBehaviour.Popref_popi_popref:
                pop = 3; break;
            default: return false;
        }
        switch (op.StackBehaviourPush)
        {
            case StackBehaviour.Push0: push = 0; break;
            case StackBehaviour.Push1: case StackBehaviour.Pushi: case StackBehaviour.Pushi8: case StackBehaviour.Pushr4:
            case StackBehaviour.Pushr8: case StackBehaviour.Pushref: push = 1; break;
            case StackBehaviour.Push1_push1: push = 2; return false;
            default: return false;
        }
        return true;
    }

    static string Describe(MethodBody body, Instruction p, int depth)
    {
        if (p == null || depth > 8) return "?";
        switch (p.OpCode.Code)
        {
            case Code.Ldarg_0:
                return body.Method.HasThis ? "self" : "arg";
            case Code.Ldarg: case Code.Ldarg_S: case Code.Ldarg_1: case Code.Ldarg_2: case Code.Ldarg_3:
                return "arg";
            case Code.Ldloc: case Code.Ldloc_S: case Code.Ldloc_0: case Code.Ldloc_1: case Code.Ldloc_2: case Code.Ldloc_3:
                return "local";
            case Code.Ldnull:
                return "null";
            case Code.Ldfld:
            {
                var f = (FieldReference)p.Operand;
                string on = Describe(body, Producer(body, p, 0), depth + 1);
                if (on != "self") return "field:" + f.Name + "@" + on;
                return (SerializedOnly(Res(f)) ? "sfield:" : "field:") + f.Name;
            }
            case Code.Ldsfld:
            {
                var f = (FieldReference)p.Operand;
                return "static:" + f.DeclaringType.Name + "." + f.Name;
            }
            case Code.Call: case Code.Callvirt:
            {
                var mr = (MethodReference)p.Operand;
                string t = mr.DeclaringType.FullName;
                if ((mr.Name == "get_transform" || mr.Name == "get_gameObject") &&
                    (t == "UnityEngine.Component" || t == "UnityEngine.GameObject" || t == "UnityEngine.Transform"))
                    return Describe(body, Producer(body, p, 0), depth + 1);
                if ((t == "UnityEngine.Component" || t == "UnityEngine.GameObject") && GetComp.Contains(mr.Name) && mr.HasThis)
                    return "getcomp:" + Describe(body, Producer(body, p, mr.Parameters.Count), depth + 1);
                return "call:" + mr.DeclaringType.Name + "." + mr.Name;
            }
            case Code.Castclass: case Code.Isinst:
                return Describe(body, Producer(body, p, 0), depth + 1);
            default:
                return "?";
        }
    }

    // A field Unity fills from the data (an instance field, public or [SerializeField], not [NonSerialized]) that no
    // code but a constructor writes: its value is what the scene holds.
    static bool SerializedOnly(FieldDefinition f)
    {
        if (f == null || f.IsStatic || f.IsNotSerialized || f.IsInitOnly) return false;
        if (!f.IsPublic && !f.CustomAttributes.Any(a => a.AttributeType.FullName == "UnityEngine.SerializeField")) return false;
        bool w;
        return WrittenOutsideCtor.TryGetValue(f, out w) ? !w : true;
    }

    static string StaticType(MethodBody body, Instruction p)
    {
        if (p == null) return "?";
        if (p.OpCode.Code == Code.Ldnull) return "null";
        string r = Returns(p);
        if (r != null) return r;
        var v = p.Operand as VariableDefinition;
        if (v != null) return v.VariableType.FullName;
        int li = -1;
        switch (p.OpCode.Code)
        {
            case Code.Ldloc_0: li = 0; break; case Code.Ldloc_1: li = 1; break;
            case Code.Ldloc_2: li = 2; break; case Code.Ldloc_3: li = 3; break;
        }
        if (li >= 0 && li < body.Variables.Count) return body.Variables[li].VariableType.FullName;
        return "?";
    }

    static bool ConstantFalse(MethodBody body, Instruction call, int argFromTop)
    {
        Instruction p = Producer(body, call, argFromTop);
        return p != null && p.OpCode.Code == Code.Ldc_I4_0;
    }

    // What makes clips act on an Animator or a GameObject other than its own controller, its Animation's clips and
    // the timelines bound to it: a playable graph's clip and controller playables, its animation outputs, the
    // shortcuts that play a clip or controller, a sampled clip, an override controller's changes.
    static bool IsAnimationApi(string t, string n, int argc, bool isNewobj)
    {
        if (t == "UnityEngine.Animator" && n == "set_runtimeAnimatorController") return true;
        if (t == "UnityEngine.AnimatorOverrideController" && (isNewobj || n.StartsWith("set_") || n == "ApplyOverrides")) return true;
        if (t == "UnityEngine.Animation" && (n == "AddClip" || n == "RemoveClip" || n == "set_clip")) return true;
        if (t == "UnityEngine.AnimationClip" && n == "SampleAnimation") return true;
        if ((t == "UnityEngine.Animations.AnimationClipPlayable" || t == "UnityEngine.Animations.AnimatorControllerPlayable" ||
             t == "UnityEngine.Animations.AnimationScriptPlayable" || t == "UnityEngine.Animations.AnimationPlayableOutput" ||
             t == "UnityEngine.Experimental.Animations.AnimationScriptPlayable") && (n == "Create" || n == "SetTarget" || n == "SetHandle"))
            return true;
        if (t == "UnityEngine.Animations.AnimationPlayableUtilities" || t == "UnityEngine.Animations.AnimationPlayableGraphExtensions") return true;
        return false;
    }

    static string Classify(MethodBody body, Instruction i, MethodReference mr, out string on)
    {
        on = null;
        string t = mr.DeclaringType.FullName;
        string n = mr.Name;
        int argc = mr.Parameters.Count;
        bool newobj = i.OpCode.Code == Code.Newobj;
        Func<string> recv = () => mr.HasThis && !newobj ? Describe(body, Producer(body, i, argc), 0) : "-";
        if (newobj && !IsAnimationApi(t, n, argc, true)) return null;
        if (t == "UnityEngine.Transform" && WalkTransform.Contains(n)) { on = recv(); return "walk"; }
        if (t == "UnityEngine.Transform" && Sibling.Contains(n)) { on = recv(); return "sibling"; }
        if ((t == "UnityEngine.Component" || t == "UnityEngine.GameObject") &&
            (n == "GetComponentsInChildren" || n == "GetComponentInChildren"))
        {
            for (int k = 0; k < argc; k++)
            {
                if (mr.Parameters[k].ParameterType.MetadataType != MetadataType.Boolean) continue;
                if (ConstantFalse(body, i, argc - 1 - k)) return null;
                on = recv();
                return "walk";
            }
            return null;
        }
        if (n == "GetEnumerator" && t == "System.Collections.IEnumerable" && mr.HasThis)
        {
            Instruction p = Producer(body, i, 0);
            if (p != null && Returns(p) == "UnityEngine.Transform") { on = Describe(body, p, 0); return "walk"; }
            return null;
        }
        if (t == "System.Linq.Enumerable" && (n == "Cast" || n == "OfType"))
        {
            Instruction p = Producer(body, i, 0);
            if (p == null || Returns(p) == "UnityEngine.Transform") { on = Describe(body, p, 0); return "walk"; }
            return null;
        }
        if (t == "UnityEngine.Object" && GlobalFind.Contains(n))
        {
            for (int k = 0; k < argc; k++)
            {
                TypeReference pt = mr.Parameters[k].ParameterType;
                if (pt.MetadataType != MetadataType.Boolean && pt.FullName != "UnityEngine.FindObjectsInactive") continue;
                if (ConstantFalse(body, i, argc - 1 - k)) return null;
                on = "-";
                return "global";
            }
            return null;
        }
        if ((t == "UnityEngine.Resources" && n == "FindObjectsOfTypeAll") ||
            (t == "UnityEngine.SceneManagement.Scene" && n == "GetRootGameObjects")) { on = "-"; return "global"; }
        if (t == "UnityEngine.Playables.PlayableDirector" && (BindingApis.Contains(n) || (n == "Play" && argc > 0)))
        {
            on = recv();
            if (n == "SetGenericBinding" || n == "SetReferenceValue") on += " value=" + StaticType(body, Producer(body, i, 0));
            return "binding";
        }
        if (IsAnimationApi(t, n, argc, newobj)) { on = recv(); return "animation"; }
        if (n == "AddComponent" && t == "UnityEngine.GameObject")
        {
            var g = mr as GenericInstanceMethod;
            if (g == null) { on = recv() + " type=?"; return "animation"; }
            string a = g.GenericArguments[0].FullName;
            if (a == "UnityEngine.Animator" || a == "UnityEngine.Animation" || a == "UnityEngine.Playables.PlayableDirector")
            { on = recv() + " type=" + a; return "animation"; }
        }
        return null;
    }

    static string Returns(Instruction p)
    {
        var mr = p.Operand as MethodReference;
        if (mr != null && (p.OpCode.Code == Code.Call || p.OpCode.Code == Code.Callvirt)) return mr.ReturnType.FullName;
        if (mr != null && p.OpCode.Code == Code.Newobj) return mr.DeclaringType.FullName;
        var f = p.Operand as FieldReference;
        if (f != null) return f.FieldType.FullName;
        return null;
    }

    // ---- load side effects ----

    static bool Bcl(string t) { return t.StartsWith("System."); }

    // Calls into code outside the scanned assemblies a field initializer may make: the BCL, value types' members
    // (Vector3.zero, new Color(...)), math, curves, and the name-to-id maps (Shader.PropertyToID,
    // Animator.StringToHash), whose ids are opaque.
    static bool PureExternal(MethodReference mr, bool newobj)
    {
        string t = mr.DeclaringType.FullName;
        if (Bcl(t) || t == "UnityEngine.Mathf" || t == "UnityEngine.AnimationCurve" || t == "UnityEngine.Gradient" ||
            t == "UnityEngine.Shader" && mr.Name == "PropertyToID" || t == "UnityEngine.Animator" && mr.Name == "StringToHash" ||
            t == "UnityEngine.Object" && (mr.Name == "op_Equality" || mr.Name == "op_Inequality" || mr.Name == "op_Implicit") ||
            (t == "UnityEngine.Behaviour" || t == "UnityEngine.Component" || t == "UnityEngine.GameObject") &&
            (mr.Name == "get_isActiveAndEnabled" || mr.Name == "get_enabled" || mr.Name == "get_gameObject" ||
             mr.Name == "get_transform" || mr.Name == "get_activeInHierarchy" || mr.Name == "get_activeSelf"))
            return true;
        TypeDefinition d = Res(mr.DeclaringType);
        if (d != null && d.IsValueType) return true;
        if (mr.Name == ".ctor" && t.StartsWith("UnityEngine."))
            return newobj ? !Derives(mr.DeclaringType, "UnityEngine.Object") : true;  // a UnityEvent; a base's constructor
        return false;
    }

    // What code run while an object loads (a constructor, and every method of the scanned assemblies it calls) does
    // beyond the objects it makes: null when nothing.
    static string SideEffects(MethodDefinition m, int depth, HashSet<MethodDefinition> seen)
    {
        if (m == null || depth > 12 || !seen.Add(m)) return null;
        if (!m.HasBody) return m.IsAbstract || m.DeclaringType.IsInterface ? "calls abstract " + m.DeclaringType.Name + "." + m.Name : null;
        foreach (Instruction i in m.Body.Instructions)
        {
            if (i.OpCode.Code == Code.Stsfld)
            {
                var f = (FieldReference)i.Operand;
                if (f.Name.StartsWith("<>9")) continue;  // the compiler's cached lambdas
                return "stores " + f.DeclaringType.Name + "." + f.Name;
            }
            if (i.OpCode.Code != Code.Call && i.OpCode.Code != Code.Callvirt && i.OpCode.Code != Code.Newobj) continue;
            var mr = (MethodReference)i.Operand;
            MethodDefinition d = Res(mr);
            if (d != null && IsScanned(d.Module))
            {
                string w = SideEffects(d, depth + 1, seen);
                if (w != null) return w;
                continue;
            }
            if (!PureExternal(mr, i.OpCode.Code == Code.Newobj))
                return (i.OpCode.Code == Code.Newobj ? "makes " : "calls ") + mr.DeclaringType.Name + "." + mr.Name;
        }
        return null;
    }

    static string LoadEffects(TypeDefinition t)
    {
        // OnAfterDeserialize runs for every loaded object, inactive or not (OnBeforeSerialize only in the editor).
        for (TypeDefinition c = t; c != null && IsScanned(c.Module); c = Res(c.BaseType))
            foreach (MethodDefinition m in c.Methods.Where(x => x.Name == "OnAfterDeserialize" ||
                                                               x.Name.EndsWith(".OnAfterDeserialize")))
            {
                string w = SideEffects(m, 0, new HashSet<MethodDefinition>());
                if (w != null) return "OnAfterDeserialize " + w;
            }
        foreach (MethodDefinition c in t.Methods.Where(m => m.IsConstructor && !m.IsStatic))
        {
            string w = SideEffects(c, 0, new HashSet<MethodDefinition>());
            if (w != null) return w;
        }
        return null;
    }

    static IEnumerable<TypeReference> Elements(TypeReference ft)
    {
        var a = ft as ArrayType;
        if (a != null) { foreach (var e in Elements(a.ElementType)) yield return e; yield break; }
        var g = ft as GenericInstanceType;
        if (g != null && g.ElementType.FullName == "System.Collections.Generic.List`1")
        { foreach (var e in Elements(g.GenericArguments[0])) yield return e; yield break; }
        yield return ft;
    }

    static bool SerializedField(FieldDefinition f)
    {
        if (f.IsStatic || f.IsNotSerialized || f.IsInitOnly) return false;
        return f.IsPublic || f.CustomAttributes.Any(a => a.AttributeType.FullName == "UnityEngine.SerializeField" ||
                                                        a.AttributeType.FullName == "UnityEngine.SerializeReference");
    }

    // The [Serializable] (and [SerializeReference]) objects a type's serialized fields can hold, with their load effect.
    static void NestedEffects(TypeDefinition t, List<TypeDefinition> all, HashSet<TypeDefinition> seen, List<string> out_, int depth)
    {
        if (depth > 8) return;
        for (TypeDefinition c = t; c != null && IsScanned(c.Module); c = Res(c.BaseType))
            foreach (FieldDefinition f in c.Fields.Where(SerializedField))
            {
                bool byRef = f.CustomAttributes.Any(a => a.AttributeType.FullName == "UnityEngine.SerializeReference");
                foreach (TypeReference e in Elements(f.FieldType))
                {
                    TypeDefinition d = Res(e);
                    if (d == null) continue;
                    var cands = new List<TypeDefinition>();
                    if (byRef) cands.AddRange(all.Where(x => !x.IsAbstract && !x.IsInterface && (x == d || Derives(x, d.FullName) ||
                                                        x.Interfaces.Any(i => i.InterfaceType.FullName == d.FullName))));
                    else if (IsScanned(d.Module) && d.IsSerializable && !Derives(d, "UnityEngine.Object")) cands.Add(d);
                    foreach (TypeDefinition x in cands)
                    {
                        if (!seen.Add(x)) continue;
                        string w = LoadEffects(x);
                        if (w != null) out_.Add(x.FullName + ": " + w);
                        NestedEffects(x, all, seen, out_, depth + 1);
                    }
                }
            }
    }

    // ---- callers, for helpers ----

    static IEnumerable<MethodDefinition> Overridden(MethodDefinition m)
    {
        if (!m.IsVirtual) yield break;
        foreach (MethodReference o in m.Overrides) { var d = Res(o); if (d != null) yield return d; }
        for (TypeDefinition b = Res(m.DeclaringType.BaseType); b != null && IsScanned(b.Module); b = Res(b.BaseType))
            foreach (MethodDefinition x in b.Methods)
                if (x.IsVirtual && x.Name == m.Name && x.Parameters.Count == m.Parameters.Count) yield return x;
        for (TypeDefinition c = m.DeclaringType; c != null && IsScanned(c.Module); c = Res(c.BaseType))
            foreach (InterfaceImplementation ii in c.Interfaces)
            {
                TypeDefinition it = Res(ii.InterfaceType);
                if (it == null || !IsScanned(it.Module)) continue;
                foreach (MethodDefinition x in it.Methods)
                    if (x.Name == m.Name && x.Parameters.Count == m.Parameters.Count) yield return x;
            }
    }

    static HashSet<MethodDefinition> CallersOf(MethodDefinition m)
    {
        var out_ = new HashSet<MethodDefinition>();
        HashSet<MethodDefinition> s;
        foreach (MethodDefinition x in new[] { m }.Concat(Overridden(m)))
            if (Callers.TryGetValue(x, out s)) out_.UnionWith(s);
        // A compiler-made class (an iterator, a lambda's closure): whoever makes it runs it.
        TypeDefinition dt = m.DeclaringType;
        if (dt.DeclaringType != null && dt.Name.StartsWith("<"))
            foreach (MethodDefinition c in dt.Methods.Where(x => x.IsConstructor))
                if (Callers.TryGetValue(c, out s)) out_.UnionWith(s);
        return out_;
    }

    static HashSet<TypeDefinition> Owners(MethodDefinition m)
    {
        var owners = new HashSet<TypeDefinition>();
        var seen = new HashSet<MethodDefinition> { m };
        var q = new Queue<KeyValuePair<MethodDefinition, int>>();
        q.Enqueue(new KeyValuePair<MethodDefinition, int>(m, 0));
        while (q.Count > 0)
        {
            var kv = q.Dequeue();
            if (kv.Value > 16) continue;
            foreach (MethodDefinition c in CallersOf(kv.Key))
            {
                TypeDefinition o = OuterDef(c.DeclaringType);
                if (IsComponent(o)) { owners.Add(o); continue; }
                if (seen.Add(c)) q.Enqueue(new KeyValuePair<MethodDefinition, int>(c, kv.Value + 1));
            }
        }
        return owners;
    }

    static int Main(string[] argv)
    {
        var resolver = new DefaultAssemblyResolver();
        foreach (string d in argv.Select(a => Path.GetDirectoryName(Path.GetFullPath(a))).Distinct()) resolver.AddSearchDirectory(d);
        var read = new ReaderParameters { AssemblyResolver = resolver };
        var modules = argv.Select(p => ModuleDefinition.ReadModule(p, read)).ToList();
        ScannedNames = new HashSet<string>(modules.Select(x => x.Assembly.Name.Name));
        var allTypes = modules.SelectMany(m => m.GetTypes()).ToList();
        // Callers (calls, constructions, delegates) and the fields code writes.
        foreach (TypeDefinition type in allTypes)
            foreach (MethodDefinition m in type.Methods.Where(x => x.HasBody))
                foreach (Instruction i in m.Body.Instructions)
                {
                    var mr = i.Operand as MethodReference;
                    if (mr != null)
                    {
                        string mt = mr.DeclaringType.FullName;
                        if (i.OpCode.Code == Code.Newobj) { TypeDefinition nt = Res(mr.DeclaringType); if (nt != null) Made.Add(nt); }
                        var gm = mr as GenericInstanceMethod;
                        if (mr.Name == "CreateInstance" && gm != null) { TypeDefinition nt = Res(gm.GenericArguments[0]); if (nt != null) Made.Add(nt); }
                        else if (mr.Name == "CreateInstance" || (mt == "System.Activator") || mr.Name == "CreateInstanceAndUnwrap" ||
                                 (mt == "System.Runtime.Serialization.FormatterServices")) MadeByReflection = true;
                        MethodDefinition d = Res(mr);
                        if (d == null) continue;
                        HashSet<MethodDefinition> s;
                        if (!Callers.TryGetValue(d, out s)) Callers[d] = s = new HashSet<MethodDefinition>();
                        s.Add(m);
                        continue;
                    }
                    if (i.OpCode.Code == Code.Stfld)
                    {
                        FieldDefinition f = Res((FieldReference)i.Operand);
                        if (f == null) continue;
                        bool w;
                        WrittenOutsideCtor.TryGetValue(f, out w);
                        WrittenOutsideCtor[f] = w || !m.IsConstructor || m.DeclaringType != f.DeclaringType;
                    }
                }
        var lines = new SortedSet<string>(StringComparer.Ordinal);
        foreach (TypeDefinition type in allTypes)
        {
            string asm = type.Module.Assembly.Name.Name;
            if (type.DeclaringType == null && IsComponent(type))
            {
                lines.Add(string.Join("\t", "type", asm, type.FullName, "-", string.Join(";", BaseChain(type)), "-"));
                string w = LoadEffects(type);
                if (w != null) lines.Add(string.Join("\t", "load", asm, type.FullName, "-", w, "-"));
                var nested = new List<string>();
                NestedEffects(type, allTypes, new HashSet<TypeDefinition>(), nested, 0);
                foreach (string n in nested) lines.Add(string.Join("\t", "load", asm, type.FullName, "-", "via " + n, "-"));
            }
            TypeDefinition outer = OuterDef(type);
            bool component = IsComponent(outer);
            foreach (MethodDefinition m in type.Methods.Where(x => x.HasBody))
            {
                HashSet<TypeDefinition> owners = null;
                foreach (Instruction i in m.Body.Instructions)
                {
                    if (i.OpCode.Code != Code.Call && i.OpCode.Code != Code.Callvirt && i.OpCode.Code != Code.Newobj) continue;
                    var mr = (MethodReference)i.Operand;
                    string on;
                    string kind = Classify(m.Body, i, mr, out on);
                    if (kind == null) continue;
                    string api = mr.DeclaringType.Name + "." + mr.Name;
                    if (component || kind == "global")
                    {
                        lines.Add(string.Join("\t", kind, asm, outer.FullName, m.Name, api, on));
                        continue;
                    }
                    if (owners == null) owners = Owners(m);
                    if (owners.Count == 0)
                        lines.Add(string.Join("\t", kind, asm, outer.FullName, m.Name, api, on + "|unowned"));
                    string made = MadeByReflection || Made.Any(x => x == outer || Derives(x, outer.FullName)) ? "via made" : "via";
                    foreach (TypeDefinition o in owners)
                        lines.Add(string.Join("\t", kind, o.Module.Assembly.Name.Name, o.FullName, "-", "via " + outer.FullName + ":" + api, made));
                }
            }
        }
        foreach (string l in lines) Console.WriteLine(l);
        return 0;
    }
}
