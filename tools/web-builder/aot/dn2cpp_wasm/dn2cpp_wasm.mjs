// Browser/Node loader for Radical's .NET 11 Browser WebAssembly dn2cpp transpiler bundle.
'use strict';

import { dotnet } from './_framework/dotnet.js';

export async function createDn2CppWasm({ onStdout = null, onStderr = null } = {}) {
  const runtime = await dotnet
    .withModuleConfig({
      print: (line) => { if (typeof onStdout === 'function') onStdout(line); },
      printErr: (line) => { if (typeof onStderr === 'function') onStderr(line); },
    })
    .create();
  const asmExports = await runtime.getAssemblyExports('dn2cpp.dll');
  return {
    runtime,
    FS: runtime.Module.FS,
    transpile({
      inputPath,
      references = [],
      outDir = '/out',
      rootAssemblies = [],
      rootAllAppMethods = true,
      preserveLists = [],
      persistentCalls = '',
      engineClasses = '',
      trimReflection = true,
      keepUiToolkit = false,
      splitBytes = 1 << 20,
    }) {
      return asmExports.RadicalDn2CppWasmExports.Transpile(
        inputPath,
        references.join('\n'),
        outDir,
        rootAssemblies.join('\n'),
        Boolean(rootAllAppMethods),
        preserveLists.join('\n'),
        persistentCalls || '',
        engineClasses || '',
        Boolean(trimReflection),
        Boolean(keepUiToolkit),
        splitBytes,
      );
    },
  };
}
