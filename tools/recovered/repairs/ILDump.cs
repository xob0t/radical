using System;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

// Prints the IL of the methods whose full name (Repairs' Namespace.Type::name(ParamTypes) form, as in the gap
// lists) contains a filter, for reading a gap against the native code. Output goes to the console only; it is
// the user's recovered code, so it stays under work/.
//
//   ILDump <dll> <filter> [<filter> ...]
static class ILDump
{
    static int Main(string[] args)
    {
        if (args.Length < 2)
        {
            Console.WriteLine("usage: ILDump <dll> <filter> [<filter> ...]");
            return 2;
        }
        var resolver = new DefaultAssemblyResolver();
        resolver.AddSearchDirectory(Path.GetDirectoryName(Path.GetFullPath(args[0])));
        ModuleDefinition module = ModuleDefinition.ReadModule(args[0], new ReaderParameters { AssemblyResolver = resolver });
        // "type:<full name>": the type's layout and fields, with their marshaling (for P/Invoke structs).
        foreach (string f in args.Skip(1).Where(a => a.StartsWith("type:")))
        {
            TypeDefinition t = module.GetTypes().FirstOrDefault(x => x.FullName == f.Substring(5));
            if (t == null) { Console.WriteLine("== no type " + f.Substring(5)); continue; }
            Console.WriteLine("== " + t.FullName + "  " + t.Attributes + " pack " + t.PackingSize + " size " + t.ClassSize);
            foreach (FieldDefinition fd in t.Fields)
                Console.WriteLine("   " + (fd.IsStatic ? "static " : "") + fd.FieldType.FullName + " " + fd.Name +
                                  (fd.HasMarshalInfo ? "  marshal " + fd.MarshalInfo.NativeType + (fd.MarshalInfo is FixedArrayMarshalInfo ? " size " + ((FixedArrayMarshalInfo)fd.MarshalInfo).Size : "") : "") +
                                  (fd.HasLayoutInfo ? "  offset " + fd.Offset : ""));
        }
        foreach (MethodDefinition m in module.GetTypes().SelectMany(t => t.Methods))
        {
            string name = Repairs.Engine.Name(m);
            if (!args.Skip(1).Any(f => name.Contains(f))) continue;
            Console.WriteLine("== " + name + "  returns " + m.ReturnType.FullName);
            if (!m.HasBody) { Console.WriteLine("   (no body)"); continue; }
            foreach (VariableDefinition v in m.Body.Variables)
                Console.WriteLine("   local V" + v.Index + ": " + v.VariableType.FullName);
            foreach (ExceptionHandler h in m.Body.ExceptionHandlers)
                Console.WriteLine("   handler " + h.HandlerType + " try " + h.TryStart.Offset.ToString("x4") + ".." + (h.TryEnd == null ? "end" : h.TryEnd.Offset.ToString("x4")) +
                                  " handler " + h.HandlerStart.Offset.ToString("x4") + (h.CatchType != null ? " catch " + h.CatchType.FullName : ""));
            foreach (Instruction i in m.Body.Instructions)
            {
                string operand = "";
                if (i.Operand is Instruction) operand = "IL_" + ((Instruction)i.Operand).Offset.ToString("x4");
                else if (i.Operand is Instruction[]) operand = string.Join(",", ((Instruction[])i.Operand).Select(t => "IL_" + t.Offset.ToString("x4")));
                else if (i.Operand is string) operand = "\"" + ((string)i.Operand).Replace("\n", "\\n") + "\"";
                else if (i.Operand is VariableDefinition) operand = "V" + ((VariableDefinition)i.Operand).Index;
                else if (i.Operand is ParameterDefinition) operand = ((ParameterDefinition)i.Operand).Name;
                else if (i.Operand != null) operand = i.Operand.ToString();
                Console.WriteLine("   IL_" + i.Offset.ToString("x4") + ": " + i.OpCode.Name + (operand.Length > 0 ? " " + operand : ""));
            }
        }
        return 0;
    }
}
