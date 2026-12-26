// Browser/Node loader for Radical's .NET 11 Browser WebAssembly dn2cpp transpiler bundle.
'use strict';

import { dotnet } from './_framework/dotnet.js';

export async function createDn2CppWasm({ onStdout = null, onStderr = null } = {}) {
  const stdoutLines = [];
  const stderrLines = [];
  const runtime = await dotnet
    .withModuleConfig({
      print: (line) => {
        stdoutLines.push(line);
        if (typeof onStdout === 'function') onStdout(line);
      },
      printErr: (line) => {
        stderrLines.push(line);
        if (typeof onStderr === 'function') onStderr(line);
        else console.error(`[dn2cpp-wasm] ${line}`);
      },
    })
    .create();
  const asmExports = await runtime.getAssemblyExports('dn2cpp.dll');
  const api = {
    runtime,
    FS: runtime.Module.FS,
    lastStdout: '',
    lastStderr: '',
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
      stdoutLines.length = 0;
      stderrLines.length = 0;
      const rc = asmExports.RadicalDn2CppWasmExports.Transpile(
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
      api.lastStdout = stdoutLines.join('\n');
      api.lastStderr = stderrLines.join('\n');
      return rc;
    },
  };
  return api;
}
