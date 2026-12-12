using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

// The game code a scene cut has to know about (tools/scene-cuts/scene_cuts.py, docs/scene-cuts.md): every call in the
// given assemblies that can reach an inactive object through the hierarchy or a scene-wide search, change what an
// Animator or a timeline plays, or depend on sibling indices, and every MonoBehaviour whose loading runs its code.
//
//   SceneWalkers <dll>... > walkers.tsv
//
// One line per site: kind, the class (full name; a nested class's outermost declaring class), the method, the API it
// calls and what it is called on. Kinds:
//   walk      Transform.GetChild/Find/FindChild/childCount/GetEnumerator (a foreach), a Transform passed as an
//             IEnumerable (Cast, OfType), GetComponent(s)InChildren with an includeInactive argument that isn't the
//             constant false
//   sibling   Transform.GetSiblingIndex/SetSiblingIndex/SetAsFirstSibling/SetAsLastSibling
//   global    FindObjectsOfType/FindObjectOfType/FindObjectsByType/FindFirstObjectByType/FindAnyObjectByType with
//             inactive objects included (not the constant false or Exclude), Resources.FindObjectsOfTypeAll,
//             Scene.GetRootGameObjects
//   animation Animator.runtimeAnimatorController set, Animation.AddClip/clip set, PlayableDirector.playableAsset set
//             or Play(asset), an AnimatorOverrideController made, AnimationClipPlayable.Create, SetGenericBinding,
//             AddComponent of an Animator, Animation or PlayableDirector (or of a Type)
//   load      a MonoBehaviour class implementing ISerializationCallbackReceiver (OnAfterDeserialize runs for inactive
//             objects too), or whose instance constructor (field initializers) stores a static field or calls
//             something other than a constructor
// "on" is what the receiver is: self (this, this.transform, this.gameObject and chains of those), field:<name> (a
// field of this class), static:<Type.name>, local, arg, call:<Type.method> (a call's result), or ? when the code
// doesn't say within the block.
static class Walkers
{
    static readonly HashSet<string> WalkTransform = new HashSet<string> { "GetChild", "Find", "FindChild", "get_childCount", "GetEnumerator" };
    static readonly HashSet<string> Sibling = new HashSet<string> { "GetSiblingIndex", "SetSiblingIndex", "SetAsFirstSibling", "SetAsLastSibling" };
    static readonly HashSet<string> GlobalFind = new HashSet<string> {
        "FindObjectsOfType", "FindObjectOfType", "FindObjectsByType", "FindFirstObjectByType", "FindAnyObjectByType" };

    static string Outer(TypeDefinition t)
    {
        while (t.DeclaringType != null) t = t.DeclaringType;
        return t.FullName;
    }

    static bool Derives(TypeReference t, string fullName)
    {
        for (int i = 0; t != null && i < 64; i++)
        {
            if (t.FullName == fullName) return true;
            TypeDefinition d;
            try { d = t.Resolve(); } catch { return false; }
            if (d == null) return false;
            t = d.BaseType;
        }
        return false;
    }

    // The instruction that pushed the value `depth` slots below the stack top just before `at` (0: the top), within
    // straight-line code; null when a branch target or an unknown stack effect comes first.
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
            case Code.Ldfld:
            {
                var f = (FieldReference)p.Operand;
                string on = Describe(body, Producer(body, p, 0), depth + 1);
                return on == "self" ? "field:" + f.Name : "field:" + f.Name + "@" + on;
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
                {
                    string on = Describe(body, Producer(body, p, 0), depth + 1);
                    return on == "self" ? "self" : on;
                }
                return "call:" + mr.DeclaringType.Name + "." + mr.Name;
            }
            case Code.Castclass: case Code.Isinst:
                return Describe(body, Producer(body, p, 0), depth + 1);
            default:
                return "?";
        }
    }

    static bool ConstantFalse(MethodBody body, Instruction call, int argFromTop)
    {
        Instruction p = Producer(body, call, argFromTop);
        return p != null && p.OpCode.Code == Code.Ldc_I4_0;
    }

    static string Classify(MethodBody body, Instruction i, MethodReference mr, out string on)
    {
        on = null;
        string t = mr.DeclaringType.FullName;
        string n = mr.Name;
        int argc = mr.Parameters.Count;
        Func<string> recv = () => mr.HasThis ? Describe(body, Producer(body, i, argc), 0) : "-";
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
        if ((t == "UnityEngine.Animator" && n == "set_runtimeAnimatorController") ||
            (t == "UnityEngine.Animation" && (n == "AddClip" || n == "set_clip")) ||
            (t == "UnityEngine.Playables.PlayableDirector" && (n == "set_playableAsset" || (n == "Play" && argc > 0) || n == "SetGenericBinding")) ||
            (t == "UnityEngine.AnimatorOverrideController" && n == ".ctor") ||
            (t.StartsWith("UnityEngine.Animations.AnimationClipPlayable") && n == "Create"))
        { on = recv(); return "animation"; }
        if (n == "AddComponent" && t == "UnityEngine.GameObject")
        {
            var g = mr as GenericInstanceMethod;
            if (g == null) { on = "type"; return "animation"; }
            string a = g.GenericArguments[0].FullName;
            if (a == "UnityEngine.Animator" || a == "UnityEngine.Animation" || a == "UnityEngine.Playables.PlayableDirector")
            { on = a; return "animation"; }
        }
        return null;
    }

    static string Returns(Instruction p)
    {
        var mr = p.Operand as MethodReference;
        if (mr != null && (p.OpCode.Code == Code.Call || p.OpCode.Code == Code.Callvirt)) return mr.ReturnType.FullName;
        var f = p.Operand as FieldReference;
        if (f != null) return f.FieldType.FullName;
        return null;
    }

    // Field initializers that only compute values: value types' members (Vector3.zero, new Color(...)), the BCL's
    // collections and helpers, math, and the name-to-id maps (Shader.PropertyToID, Animator.StringToHash), whose ids
    // are opaque.
    static bool PureCall(MethodReference mr)
    {
        string t = mr.DeclaringType.FullName;
        if (mr.Name == ".ctor") return true;  // a base constructor, a struct's
        if (t == "System.Runtime.CompilerServices.RuntimeHelpers" || t.StartsWith("System.Collections.Generic.") ||
            t == "System.Math" || t == "System.String" || t == "System.Type" || t == "System.Array" ||
            t == "UnityEngine.Mathf" || t == "UnityEngine.Shader" && mr.Name == "PropertyToID" ||
            t == "UnityEngine.Animator" && mr.Name == "StringToHash" || t == "UnityEngine.AnimationCurve" ||
            t == "UnityEngine.Gradient") return true;
        try
        {
            TypeDefinition d = mr.DeclaringType.Resolve();
            if (d != null && d.IsValueType) return true;
        }
        catch { }
        return false;
    }

    static string CtorSideEffects(MethodDefinition ctor)
    {
        if (!ctor.HasBody) return null;
        foreach (Instruction i in ctor.Body.Instructions)
        {
            if (i.OpCode.Code == Code.Stsfld) return "stores " + ((FieldReference)i.Operand).Name;
            if (i.OpCode.Code == Code.Call || i.OpCode.Code == Code.Callvirt)
            {
                var mr = (MethodReference)i.Operand;
                if (!PureCall(mr)) return "calls " + mr.DeclaringType.Name + "." + mr.Name;
            }
        }
        return null;
    }

    static int Main(string[] argv)
    {
        var resolver = new DefaultAssemblyResolver();
        foreach (string d in argv.Select(a => Path.GetDirectoryName(Path.GetFullPath(a))).Distinct()) resolver.AddSearchDirectory(d);
        var read = new ReaderParameters { AssemblyResolver = resolver };
        var lines = new SortedSet<string>(StringComparer.Ordinal);
        foreach (string path in argv)
        {
            ModuleDefinition module = ModuleDefinition.ReadModule(path, read);
            string asm = module.Assembly.Name.Name;
            foreach (TypeDefinition type in module.GetTypes())
            {
                if (type.DeclaringType == null && Derives(type, "UnityEngine.MonoBehaviour"))
                {
                    if (type.Interfaces.Any(x => x.InterfaceType.FullName == "UnityEngine.ISerializationCallbackReceiver"))
                        lines.Add(string.Join("\t", "load", asm, type.FullName, "-", "ISerializationCallbackReceiver", "-"));
                    foreach (MethodDefinition c in type.Methods.Where(m => m.IsConstructor && !m.IsStatic))
                    {
                        string why = CtorSideEffects(c);
                        if (why != null) lines.Add(string.Join("\t", "load", asm, type.FullName, ".ctor", why, "-"));
                    }
                }
                foreach (MethodDefinition m in type.Methods)
                {
                    if (!m.HasBody) continue;
                    foreach (Instruction i in m.Body.Instructions)
                    {
                        if (i.OpCode.Code != Code.Call && i.OpCode.Code != Code.Callvirt && i.OpCode.Code != Code.Newobj) continue;
                        var mr = (MethodReference)i.Operand;
                        string on;
                        string kind = Classify(m.Body, i, mr, out on);
                        if (kind == null) continue;
                        lines.Add(string.Join("\t", kind, asm, Outer(type), m.Name, mr.DeclaringType.Name + "." + mr.Name, on));
                    }
                }
            }
        }
        foreach (string l in lines) Console.WriteLine(l);
        return 0;
    }
}
