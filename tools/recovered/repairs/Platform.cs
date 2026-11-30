using System;
using System.Collections.Generic;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

// The platform pass: takes Steamworks out of the game's code, so T2D's recovered builds start and run without Steam,
// on PC and on the Vita, and never call steam_api64 (AGENTS.md, "Content"; docs/recovered.md, "Steam").
// Adapted from the T2D port's platform pass (t2d-no-fate-vita, MIT: tools/downgrade/compat/rewriter/PlatformRules.cs
// and PlatformPasses.cs, docs/platform.md "Store services"). Unlike the port, Radical keeps Unity 6's engine and
// class libraries and InControl, and has no compat assembly: every change is made inside Assembly-CSharp, and what
// the port sent to T2DCompat.Store becomes the default the call would return.
//
// What it does, by rule (each must match exactly as described, or the run fails; see Run):
// - Stubbed: SteamManager (every method of it and of its closures, but not its constructors), Utils.setSteamDeck() and
//   UnityMain.dlcSteamFound(int), each by its full signature, return their defaults. Nothing makes a SteamManager any
//   more (Sequences), so its Awake never calls SteamAPI.InitEx or RestartAppIfNecessary and never quits.
// - Sequences: UnityMain.Start's `SteamManager.getInstance().m_bInitialized` is true, so the game runs Main.main()
//   without waiting for Steam; the rule pins the branch after it and checks that true reaches Main.main() and false
//   doesn't. Utils.initUtils sets STEAM_BUILD false and STEAM_DECK false.
// - Defaults: SteamUserStats.SetAchievement, SetStat and StoreStats become "pop the arguments, push false". The
//   game's own unlocks stay: Achievements.unlock records the achievement in the save and, with STEAM_BUILD false,
//   shows its own banner.
// - Forwards: Utils.systemLanguageSteam is Utils.systemLanguageStandalone (Application.systemLanguage), which it
//   fell back to without Steam.
// - Prune: what still names Steamworks after that is dead metadata: SteamManager's callback and call-result fields,
//   its callbacks (OnGameOverlayActivated, OnUserStatsReceived, the closures' b__0), LeaderboardState.Handle, the
//   locals of the stubbed bodies, the three List<CallResult<T>> stores in SteamManager's static constructor, and
//   SteamAPIDebugTextHook's MonoPInvokeCallback(typeof(SteamAPIWarningMessageHook_t)). Members are removed only if
//   no instruction left in the module names them; a local only if no instruction uses it (it becomes object).
// - Then nothing in the module may name the Steamworks assembly (SteamRefs.cs), and its assembly reference goes.
//   So UnityLinker needs no Steamworks.dll: build.py roots only Assembly-CSharp and InControl.
//
// STEAM_BUILD false is the port's choice, and the game's plain PC build: HighscoreTable shows local scores (with
// true it asks SteamManager for leaderboards, which here would never answer), MainMenu.showOptions lists the
// game's own achievements (it hides them on Steam), and Achievements.unlock shows the game's own banner (it leaves
// that to Steam's overlay on Steam). STEAM_DECK false: no Steam Deck glyphs. The other switches (CONSOLE_BUILD and
// the PS4/PS5/Xbox ones from Application.platform, FULL_SCREEN, NO_EXIT, VIBRATION_BUILD, CIRCLE_ENTER) keep the
// game's own logic. Utils.setSteamBuild (STEAM_BUILD = true) has no caller and is left alone.
//
// C# 5 and Mono.Cecil 0.10.0-beta6, like the port's tools.
static class Platform
{
    public const string GameAssembly = "Assembly-CSharp";
    public const string Steam = "Steamworks";

    // { type, method }: the body returns the default (null, false, 0, a zeroed struct; out parameters zeroed). "*"
    // is every method of the type and of its nested types but the constructors. Otherwise the method is its full
    // signature (MethodDefinition.FullName), and exactly one method of the type must have it: an overload is left
    // alone, and a changed signature is NO MATCH.
    public static readonly string[][] Stubbed =
    {
        new[] { "com.twissgreen.unity.SteamManager", "*" },
        // ISteamUtils.IsSteamRunningOnSteamDeck; no caller (initUtils inlined it, see Sequences).
        new[] { "com.twissgreen.engine.utils.Utils", "System.Void com.twissgreen.engine.utils.Utils::setSteamDeck()" },
        // ISteamApps.BIsDlcInstalled (a Rewind gap); no caller.
        new[] { "com.twissgreen.unity.UnityMain", "System.Boolean com.twissgreen.unity.UnityMain::dlcSteamFound(System.Int32)" },
    };

    // { method, value, instruction... }: a run of instructions, each its opcode and operand as Cecil prints them
    // (Show: a branch is its opcode alone, in the long form), that matches exactly once in the method and becomes
    // `ldc.i4 <value>`. An instruction written "> ..." must follow the run and stays. The run must push one value,
    // and no branch may land inside it. A last "=> <instruction>" is the continuation: run from the constant, the
    // instructions that follow (constants, ceq, the branches they decide, then straight-line code and br) must
    // reach it with the value, and must not reach it with the opposite truth value. That pins which way the branch
    // goes, so a check written the other way round fails the pass instead of being made always true.
    public static readonly string[][] Sequences =
    {
        // if (!SteamManager.getInstance().m_bInitialized) return; ... Main.main();
        // Rewind writes the test as `m_bInitialized == 0`, then brtrue past the start-up.
        new[]
        {
            "com.twissgreen.unity.UnityMain::Start", "1",
            "call com.twissgreen.unity.SteamManager com.twissgreen.unity.SteamManager::getInstance()",
            "ldfld System.Boolean com.twissgreen.unity.SteamManager::m_bInitialized",
            "> ldc.i4.0",
            "> ceq",
            "> brtrue",
            "=> call System.Void com.bitmapbureau.terminator.Main::main()",
        },
        // STEAM_BUILD = true;
        new[]
        {
            "com.twissgreen.engine.utils.Utils::initUtils", "0",
            "ldc.i4.1",
            "> stsfld System.Boolean com.twissgreen.engine.utils.Utils::STEAM_BUILD",
        },
        // STEAM_DECK = SteamUtils.IsSteamRunningOnSteamDeck(); (inlined)
        new[]
        {
            "com.twissgreen.engine.utils.Utils::initUtils", "0",
            "call System.Void Steamworks.InteropHelp::TestIfAvailableClient()",
            "call System.IntPtr Steamworks.CSteamAPIContext::GetSteamUtils()",
            "call System.Boolean Steamworks.NativeMethods::ISteamUtils_IsSteamRunningOnSteamDeck(System.IntPtr)",
            "> stsfld System.Boolean com.twissgreen.engine.utils.Utils::STEAM_DECK",
        },
    };

    // Callees (MethodReference.FullName) that become their default result after their arguments are popped, in every
    // method of the module. { callee, expected sites }.
    public static readonly string[][] Defaults =
    {
        // Achievements.unlock, Platform.awardTrophy, mapTrophiesAndAward.
        new[] { "System.Boolean Steamworks.SteamUserStats::SetAchievement(System.String)", "3" },
        new[] { "System.Boolean Steamworks.SteamUserStats::StoreStats()", "3" },
        // Game.storyModeCompleted (2), Platform.sendEventTotalKills (1), sendEventCompleteGame (2).
        new[] { "System.Boolean Steamworks.SteamUserStats::SetStat(System.String,System.Int32)", "5" },
    };

    // { method, target }: the method's body calls the other method of its type with the same signature.
    public static readonly string[][] Forwards =
    {
        new[] { "com.twissgreen.engine.utils.Utils::systemLanguageSteam", "systemLanguageStandalone" },
    };

    // { type, field }: in the type's constructors, `newobj <parameterless ctor>; [stloc n; ldloc n;] st(s)fld field`
    // is removed, so Prune can remove the field. Each must match once.
    public static readonly string[][] ConstructorStores =
    {
        new[] { "com.twissgreen.unity.SteamManager", "_pendingFinds" },
        new[] { "com.twissgreen.unity.SteamManager", "_pendingUploads" },
        new[] { "com.twissgreen.unity.SteamManager", "_pendingDownloads" },
    };

    // The methods the rules changed, for the stack check.
    static HashSet<MethodDefinition> changed;

    public static int Run(ModuleDefinition module, List<string> log, List<string> errors)
    {
        changed = new HashSet<MethodDefinition>();
        int sites = 0;
        sites += Stubs(module, log, errors);
        sites += RunSequences(module, log, errors);
        sites += RunDefaults(module, log, errors);
        sites += RunForwards(module, log, errors);
        sites += RunConstructorStores(module, log, errors);
        // The engine's stack check (the port's Edit.cs): depths agree where paths meet, no underflow, ret right.
        foreach (MethodDefinition m in changed)
        {
            string bad = Repairs.StackCheck.Check(m);
            if (bad != null) errors.Add("platform: " + Repairs.Engine.Name(m) + ": " + bad);
        }
        if (errors.Count > 0) return sites;
        sites += Prune(module, log, errors);
        // The module's type reference table is still the file's until it is written; RecoveredRepairs checks the
        // written assembly again with it (SteamRefs.Find with typeRefs).
        SteamRefs.Report left = SteamRefs.Find(module, Steam, false);
        foreach (KeyValuePair<string, int> kv in left.Sites)
            errors.Add("platform: still names " + Steam + ": " + kv.Key + " in " + string.Join(" ", left.Users[kv.Key]));
        foreach (string o in left.Other) errors.Add("platform: still names " + Steam + ": " + o);
        if (errors.Count > 0) return sites;
        AssemblyNameReference steam = module.AssemblyReferences.FirstOrDefault(a => a.Name == Steam);
        if (steam != null)
        {
            module.AssemblyReferences.Remove(steam);
            log.Add("PLATFORM assembly reference " + steam.FullName + " removed");
        }
        return sites;
    }

    // ---- the rules ----

    static int Stubs(ModuleDefinition module, List<string> log, List<string> errors)
    {
        int total = 0;
        foreach (string[] rule in Stubbed)
        {
            TypeDefinition type = module.GetType(rule[0]);
            if (type == null) { errors.Add("platform stub " + rule[0] + "::" + rule[1] + ": NO MATCH (no type)"); continue; }
            MethodDefinition[] methods;
            if (rule[1] == "*")
                methods = SteamRefs.AllTypes(new[] { type }).SelectMany(t => t.Methods).Where(m => m.HasBody && !m.IsConstructor).ToArray();
            else
            {
                methods = type.Methods.Where(m => m.FullName == rule[1]).ToArray();
                if (methods.Length != 1 || !methods[0].HasBody || methods[0].IsConstructor)
                {
                    string name = rule[1].Substring(rule[1].IndexOf("::", StringComparison.Ordinal) + 2);
                    name = name.Substring(0, name.IndexOf('('));
                    errors.Add("platform stub " + rule[1] + ": " + (methods.Length == 0 ? "NO MATCH" : methods.Length + " matches, or no body") +
                               "; " + rule[0] + " has " + string.Join(", ", type.Methods.Where(m => m.Name == name).Select(m => m.FullName).DefaultIfEmpty("no " + name)));
                    continue;
                }
            }
            if (methods.Length == 0) { errors.Add("platform stub " + rule[0] + "::" + rule[1] + ": NO MATCH"); continue; }
            foreach (MethodDefinition method in methods)
            {
                string why = Stub(method);
                if (why != null) { errors.Add("platform stub " + method.FullName + ": " + why); continue; }
                changed.Add(method);
                log.Add("PLATFORM stub " + Repairs.Engine.Name(method));
                total++;
            }
        }
        return total;
    }

    static int RunSequences(ModuleDefinition module, List<string> log, List<string> errors)
    {
        int total = 0;
        foreach (string[] rule in Sequences)
        {
            MethodDefinition method = FindMethod(module, rule[0], errors);
            if (method == null) { errors.Add("platform sequence in " + rule[0] + ": NO MATCH (no method)"); continue; }
            string[] wanted = rule.Skip(2).ToArray();
            string continuation = wanted.Length > 0 && wanted[wanted.Length - 1].StartsWith("=> ") ? wanted[wanted.Length - 1].Substring(3) : null;
            if (continuation != null) wanted = wanted.Take(wanted.Length - 1).ToArray();
            int replaced = wanted.TakeWhile(w => !w.StartsWith("> ")).Count();
            string[] pattern = wanted.Select(w => w.StartsWith("> ") ? w.Substring(2) : w).ToArray();
            if (replaced == 0 || wanted.Skip(replaced).Any(w => !w.StartsWith("> ")) || wanted.Any(w => w.StartsWith("=> ")))
            {
                errors.Add("platform sequence in " + rule[0] + ": kept instructions must come last, and the continuation after them");
                continue;
            }
            List<int> starts = Find(method, pattern);
            if (starts.Count != 1)
            {
                errors.Add("platform sequence in " + rule[0] + ": " + starts.Count + " matches of " + pattern[0] + " ..., not 1");
                continue;
            }
            IList<Instruction> all = method.Body.Instructions;
            int at = starts[0];
            var inner = new HashSet<Instruction>(Enumerable.Range(at + 1, replaced - 1).Select(i => all[i]));
            if (Targeted(method.Body, inner))
            {
                errors.Add("platform sequence in " + rule[0] + ": a branch or handler lands inside it");
                continue;
            }
            int value = int.Parse(rule[1]);
            if (continuation != null)
            {
                // From the instruction after the run, with the run's value on the stack and then with its opposite.
                Instruction next = at + replaced < all.Count ? all[at + replaced] : null;
                bool with = Reaches(next, value, continuation), without = Reaches(next, value != 0 ? 0 : 1, continuation);
                if (!with || without)
                {
                    errors.Add("platform sequence in " + rule[0] + ": " + (with ? "reaches " + continuation + " whatever the value" :
                               "doesn't reach " + continuation + " with " + value) + " (the branch after the run goes the other way)");
                    continue;
                }
            }
            // The first instruction is kept as the constant, so branches to it still land on the run's value.
            all[at].OpCode = value == 0 ? OpCodes.Ldc_I4_0 : value == 1 ? OpCodes.Ldc_I4_1 : OpCodes.Ldc_I4;
            all[at].Operand = value == 0 || value == 1 ? null : (object)value;
            ILProcessor il = method.Body.GetILProcessor();
            foreach (Instruction gone in inner) il.Remove(gone);
            changed.Add(method);
            log.Add("PLATFORM sequence " + Repairs.Engine.Name(method) + ": " + string.Join("; ", pattern.Take(replaced)) + " -> ldc.i4 " + rule[1]);
            total++;
        }
        return total;
    }

    static int RunDefaults(ModuleDefinition module, List<string> log, List<string> errors)
    {
        int total = 0;
        foreach (string[] rule in Defaults)
        {
            int count = 0;
            foreach (TypeDefinition type in SteamRefs.AllTypes(module.Types))
                foreach (MethodDefinition method in type.Methods.Where(m => m.HasBody))
                    foreach (Instruction call in method.Body.Instructions.ToArray())
                    {
                        var callee = call.Operand as MethodReference;
                        if (callee == null || callee.FullName != rule[0]) continue;
                        if (call.OpCode != OpCodes.Call || callee.HasThis)
                        {
                            errors.Add("platform default " + rule[0] + ": " + call.OpCode + " in " + method.FullName + ", not a static call");
                            continue;
                        }
                        if (callee.ReturnType.MetadataType != MetadataType.Boolean)
                        {
                            errors.Add("platform default " + rule[0] + ": returns " + callee.ReturnType.FullName + ", not bool");
                            continue;
                        }
                        // pop each argument, then push false; the call instruction itself becomes the first of these,
                        // so a branch to the call still lands at the same place.
                        ILProcessor il = method.Body.GetILProcessor();
                        Instruction last = call;
                        int pops = callee.Parameters.Count;
                        if (pops == 0) { call.OpCode = OpCodes.Ldc_I4_0; call.Operand = null; }
                        else
                        {
                            call.OpCode = OpCodes.Pop; call.Operand = null;
                            for (int i = 1; i < pops; i++) { Instruction p = il.Create(OpCodes.Pop); il.InsertAfter(last, p); last = p; }
                            il.InsertAfter(last, il.Create(OpCodes.Ldc_I4_0));
                        }
                        changed.Add(method);
                        log.Add("PLATFORM default " + Repairs.Engine.Name(method) + ": " + rule[0] + " -> false");
                        count++;
                    }
            if (count != int.Parse(rule[1]))
                errors.Add("platform default " + rule[0] + ": " + count + " sites, not " + rule[1] + (count == 0 ? " (NO MATCH)" : ""));
            total += count;
        }
        return total;
    }

    static int RunForwards(ModuleDefinition module, List<string> log, List<string> errors)
    {
        int total = 0;
        foreach (string[] rule in Forwards)
        {
            MethodDefinition method = FindMethod(module, rule[0], errors);
            if (method == null) { errors.Add("platform forward " + rule[0] + ": NO MATCH"); continue; }
            MethodDefinition target = method.DeclaringType.Methods.FirstOrDefault(m => m.Name == rule[1] && m.IsStatic == method.IsStatic &&
                m.ReturnType.FullName == method.ReturnType.FullName &&
                m.Parameters.Select(p => p.ParameterType.FullName).SequenceEqual(method.Parameters.Select(p => p.ParameterType.FullName)));
            if (target == null) { errors.Add("platform forward " + rule[0] + ": no " + rule[1] + " of the same signature"); continue; }
            ILProcessor il = NewBody(method);
            if (method.HasThis) il.Emit(OpCodes.Ldarg_0);
            foreach (ParameterDefinition parameter in method.Parameters) il.Emit(OpCodes.Ldarg, parameter);
            il.Emit(method.IsStatic ? OpCodes.Call : OpCodes.Callvirt, target);
            il.Emit(OpCodes.Ret);
            changed.Add(method);
            log.Add("PLATFORM forward " + Repairs.Engine.Name(method) + " -> " + rule[1]);
            total++;
        }
        return total;
    }

    static int RunConstructorStores(ModuleDefinition module, List<string> log, List<string> errors)
    {
        int total = 0;
        foreach (string[] rule in ConstructorStores)
        {
            TypeDefinition type = module.GetType(rule[0]);
            FieldDefinition field = type == null ? null : type.Fields.FirstOrDefault(f => f.Name == rule[1]);
            if (field == null) { errors.Add("platform constructor store " + rule[0] + "::" + rule[1] + ": NO MATCH (no field)"); continue; }
            int count = 0;
            foreach (MethodDefinition ctor in type.Methods.Where(m => m.IsConstructor && m.HasBody))
            {
                IList<Instruction> all = ctor.Body.Instructions;
                for (int i = 0; i < all.Count; i++)
                {
                    if ((all[i].OpCode != OpCodes.Stsfld && all[i].OpCode != OpCodes.Stfld) || !(all[i].Operand is FieldReference) ||
                        ((FieldReference)all[i].Operand).Resolve() != field) continue;
                    // newobj (no arguments) [stloc n; ldloc n] st(s)fld; an instance store also has its `this` before.
                    int start = i - 1;
                    if (start >= 1 && IsLdloc(all[start]) && IsStloc(all[start - 1]) && Local(ctor.Body, all[start]) == Local(ctor.Body, all[start - 1])) start -= 2;
                    var ctorRef = start >= 0 ? all[start].Operand as MethodReference : null;
                    if (start < 0 || all[start].OpCode != OpCodes.Newobj || ctorRef == null || ctorRef.Parameters.Count != 0) continue;
                    if (field.IsStatic != (all[i].OpCode == OpCodes.Stsfld)) continue;
                    if (!field.IsStatic) { if (start == 0 || all[start - 1].OpCode != OpCodes.Ldarg_0) continue; start--; }
                    var run = new HashSet<Instruction>(Enumerable.Range(start, i - start + 1).Select(k => all[k]));
                    if (Targeted(ctor.Body, run))
                    {
                        errors.Add("platform constructor store " + rule[0] + "::" + rule[1] + ": a branch lands inside it");
                        break;
                    }
                    ILProcessor il = ctor.Body.GetILProcessor();
                    foreach (Instruction gone in run) il.Remove(gone);
                    changed.Add(ctor);
                    log.Add("PLATFORM constructor store " + Repairs.Engine.Name(ctor) + ": " + rule[1] + " no longer set");
                    count++;
                    break;
                }
            }
            if (count != 1) errors.Add("platform constructor store " + rule[0] + "::" + rule[1] + ": " + count + " matches, not 1");
            total += count;
        }
        return total;
    }

    // Dead metadata that names Steamworks: fields and methods no instruction names, attributes, unused locals.
    static int Prune(ModuleDefinition module, List<string> log, List<string> errors)
    {
        var usedFields = new HashSet<FieldDefinition>();
        var usedMethods = new HashSet<MethodDefinition>();
        foreach (TypeDefinition type in SteamRefs.AllTypes(module.Types))
            foreach (MethodDefinition method in type.Methods.Where(m => m.HasBody))
                foreach (Instruction instruction in method.Body.Instructions)
                {
                    var f = instruction.Operand as FieldReference;
                    if (f != null) { FieldDefinition d = f.Resolve(); if (d != null) usedFields.Add(d); }
                    var m = instruction.Operand as MethodReference;
                    if (m != null) { MethodDefinition d = (m is GenericInstanceMethod ? ((GenericInstanceMethod)m).ElementMethod : m).Resolve(); if (d != null) usedMethods.Add(d); }
                }
        int n = 0;
        foreach (TypeDefinition type in SteamRefs.AllTypes(module.Types).ToArray())
        {
            foreach (FieldDefinition field in type.Fields.ToArray())
            {
                if (!SteamRefs.Names(field.FieldType, Steam)) continue;
                if (usedFields.Contains(field)) { errors.Add("platform prune: field " + type.FullName + "::" + field.Name + " names " + Steam + " and is still used"); continue; }
                type.Fields.Remove(field);
                log.Add("PLATFORM prune field " + type.FullName + "::" + field.Name + " : " + field.FieldType.FullName);
                n++;
            }
            foreach (MethodDefinition method in type.Methods.ToArray())
            {
                bool signature = SteamRefs.Names(method.ReturnType, Steam) || method.Parameters.Any(p => SteamRefs.Names(p.ParameterType, Steam));
                if (signature)
                {
                    if (usedMethods.Contains(method) || method.IsVirtual || method.IsConstructor)
                    {
                        errors.Add("platform prune: method " + Repairs.Engine.Name(method) + " names " + Steam + " in its signature and is still used, virtual or a constructor");
                        continue;
                    }
                    log.Add("PLATFORM prune method " + Repairs.Engine.Name(method));
                    type.Methods.Remove(method);
                    n++;
                    continue;
                }
                foreach (CustomAttribute a in method.CustomAttributes.ToArray())
                {
                    if (!SteamRefs.Names(a, Steam)) continue;
                    method.CustomAttributes.Remove(a);
                    log.Add("PLATFORM prune attribute [" + a.AttributeType.FullName + "] on " + Repairs.Engine.Name(method));
                    n++;
                }
                if (!method.HasBody) continue;
                var usedLocals = new HashSet<VariableDefinition>();
                foreach (Instruction i in method.Body.Instructions)
                {
                    VariableDefinition v = Local(method.Body, i);
                    if (v != null) usedLocals.Add(v);
                }
                foreach (VariableDefinition v in method.Body.Variables)
                {
                    if (!SteamRefs.Names(v.VariableType, Steam)) continue;
                    if (usedLocals.Contains(v)) { errors.Add("platform prune: local V" + v.Index + " of " + Repairs.Engine.Name(method) + " names " + Steam + " and is still used"); continue; }
                    // Removing a local would renumber the others; an unused one becomes object.
                    v.VariableType = module.TypeSystem.Object;
                    n++;
                }
            }
        }
        return n;
    }

    // ---- helpers ----

    static MethodDefinition FindMethod(ModuleDefinition module, string name, List<string> errors)
    {
        int split = name.IndexOf("::", StringComparison.Ordinal);
        TypeDefinition type = module.GetType(name.Substring(0, split));
        if (type == null) return null;
        MethodDefinition[] found = type.Methods.Where(m => m.Name == name.Substring(split + 2) && m.HasBody).ToArray();
        if (found.Length > 1) errors.Add("platform rule " + name + ": " + found.Length + " methods of that name");
        return found.Length == 1 ? found[0] : null;
    }

    // An instruction as the rules write it: opcode and operand. A branch is its opcode alone, in the long form
    // (Rewind writes the short forms; where it lands is the continuation's business, not the text's).
    public static string Show(Instruction instruction)
    {
        if (instruction.OpCode.OperandType == OperandType.ShortInlineBrTarget || instruction.OpCode.OperandType == OperandType.InlineBrTarget)
        {
            string name = instruction.OpCode.Name;
            return name.EndsWith(".s") ? name.Substring(0, name.Length - 2) : name;
        }
        var member = instruction.Operand as MemberReference;
        return instruction.OpCode.Name + (member != null ? " " + member.FullName : instruction.Operand != null ? " " + instruction.Operand : "");
    }

    // Whether running from `from` with `value` on the stack reaches the instruction shown as `wanted`. While the
    // stack holds known values, only constants, ceq, nop and the branches they decide are followed; once it is
    // empty, straight-line code and unconditional branches. Anything else (a branch on an unknown value, a ret, a
    // throw, an instruction that would use a known value) stops the walk without reaching it.
    static bool Reaches(Instruction from, int value, string wanted)
    {
        var stack = new Stack<int>();
        stack.Push(value);
        Instruction i = from;
        for (int steps = 0; i != null && steps < 512; steps++)
        {
            if (stack.Count == 0 && Show(i) == wanted) return true;
            Code c = i.OpCode.Code;
            if (c == Code.Nop) { i = i.Next; continue; }
            if (c == Code.Br || c == Code.Br_S) { i = (Instruction)i.Operand; continue; }
            if (stack.Count > 0)
            {
                int k;
                if (Constant(i, out k)) { stack.Push(k); i = i.Next; continue; }
                if (c == Code.Ceq && stack.Count >= 2) { int b = stack.Pop(), a = stack.Pop(); stack.Push(a == b ? 1 : 0); i = i.Next; continue; }
                if (c == Code.Brtrue || c == Code.Brtrue_S || c == Code.Brfalse || c == Code.Brfalse_S)
                {
                    bool taken = (stack.Pop() != 0) == (c == Code.Brtrue || c == Code.Brtrue_S);
                    i = taken ? (Instruction)i.Operand : i.Next;
                    continue;
                }
                return false;
            }
            FlowControl f = i.OpCode.FlowControl;
            if (f == FlowControl.Cond_Branch || f == FlowControl.Branch || f == FlowControl.Return || f == FlowControl.Throw) return false;
            i = i.Next;
        }
        return false;
    }

    static bool Constant(Instruction i, out int value)
    {
        switch (i.OpCode.Code)
        {
            case Code.Ldc_I4_M1: value = -1; return true;
            case Code.Ldc_I4_0: value = 0; return true;
            case Code.Ldc_I4_1: value = 1; return true;
            case Code.Ldc_I4_2: value = 2; return true;
            case Code.Ldc_I4_3: value = 3; return true;
            case Code.Ldc_I4_4: value = 4; return true;
            case Code.Ldc_I4_5: value = 5; return true;
            case Code.Ldc_I4_6: value = 6; return true;
            case Code.Ldc_I4_7: value = 7; return true;
            case Code.Ldc_I4_8: value = 8; return true;
            case Code.Ldc_I4_S: value = (sbyte)i.Operand; return true;
            case Code.Ldc_I4: value = (int)i.Operand; return true;
        }
        value = 0;
        return false;
    }

    static List<int> Find(MethodDefinition method, string[] wanted)
    {
        var starts = new List<int>();
        IList<Instruction> all = method.Body.Instructions;
        for (int i = 0; i + wanted.Length <= all.Count; i++)
        {
            bool match = true;
            for (int j = 0; j < wanted.Length && match; j++) match = Show(all[i + j]) == wanted[j];
            if (match) starts.Add(i);
        }
        return starts;
    }

    static bool Targeted(MethodBody body, HashSet<Instruction> instructions)
    {
        foreach (Instruction instruction in body.Instructions)
        {
            if (instruction.Operand is Instruction && instructions.Contains((Instruction)instruction.Operand)) return true;
            var targets = instruction.Operand as Instruction[];
            if (targets != null && targets.Any(instructions.Contains)) return true;
        }
        return body.ExceptionHandlers.Any(h => instructions.Contains(h.TryStart) || instructions.Contains(h.TryEnd) ||
            instructions.Contains(h.HandlerStart) || instructions.Contains(h.HandlerEnd) || (h.FilterStart != null && instructions.Contains(h.FilterStart)));
    }

    static bool IsStloc(Instruction i)
    {
        Code c = i.OpCode.Code;
        return c == Code.Stloc || c == Code.Stloc_S || c == Code.Stloc_0 || c == Code.Stloc_1 || c == Code.Stloc_2 || c == Code.Stloc_3;
    }

    static bool IsLdloc(Instruction i)
    {
        Code c = i.OpCode.Code;
        return c == Code.Ldloc || c == Code.Ldloc_S || c == Code.Ldloc_0 || c == Code.Ldloc_1 || c == Code.Ldloc_2 || c == Code.Ldloc_3;
    }

    // The local an instruction loads, stores or takes the address of, or null.
    static VariableDefinition Local(MethodBody body, Instruction i)
    {
        if (i.Operand is VariableDefinition) return (VariableDefinition)i.Operand;
        switch (i.OpCode.Code)
        {
            case Code.Ldloc_0: case Code.Stloc_0: return body.Variables.Count > 0 ? body.Variables[0] : null;
            case Code.Ldloc_1: case Code.Stloc_1: return body.Variables.Count > 1 ? body.Variables[1] : null;
            case Code.Ldloc_2: case Code.Stloc_2: return body.Variables.Count > 2 ? body.Variables[2] : null;
            case Code.Ldloc_3: case Code.Stloc_3: return body.Variables.Count > 3 ? body.Variables[3] : null;
        }
        return null;
    }

    static ILProcessor NewBody(MethodDefinition method)
    {
        method.Body = new MethodBody(method) { InitLocals = true };
        return method.Body.GetILProcessor();
    }

    // The port's PlatformStub (StubAssembly's stub): returns the result type's default; out parameters zeroed first.
    static string Stub(MethodDefinition method)
    {
        TypeReference returns = method.ReturnType;
        if (returns.IsByReference) return "it returns by reference";
        ILProcessor il = NewBody(method);
        foreach (ParameterDefinition parameter in method.Parameters)
        {
            if (!parameter.IsOut || !(parameter.ParameterType is ByReferenceType)) continue;
            il.Emit(OpCodes.Ldarg, parameter);
            il.Emit(OpCodes.Initobj, ((ByReferenceType)parameter.ParameterType).ElementType);
        }
        if (returns.IsValueType || returns.IsGenericParameter)
        {
            var local = new VariableDefinition(returns);
            method.Body.Variables.Add(local);
            il.Emit(OpCodes.Ldloca, local);
            il.Emit(OpCodes.Initobj, returns);
            il.Emit(OpCodes.Ldloc, local);
        }
        else if (returns.MetadataType != MetadataType.Void) il.Emit(OpCodes.Ldnull);
        il.Emit(OpCodes.Ret);
        return null;
    }
}
