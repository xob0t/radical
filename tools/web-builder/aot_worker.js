// Browser Web Worker for parallel ARMv7-A C++ TU compilation via Radical's llvm.wasm + wasi_vfs.js.
// Receives shared llvmModule + headers + generated.h + PCH once on `init`, then compiles TUs on demand.
'use strict';

import { compileTu } from './aot_compile.js';

let state = null;

self.onmessage = async ({ data }) => {
  try {
    if (data.cmd === 'init') {
      state = {
        llvmModule: data.llvmModule,
        headers: data.headers,
        generatedH: data.generatedH,
        pchBytes: data.pchBytes,
        extraFlags: data.extraFlags || [],
        cxxVersion: data.cxxVersion || null,
      };
      self.postMessage({ id: data.id, ok: true });
      return;
    }

    if (data.cmd === 'compile') {
      if (!state) throw new Error('aot_worker not initialized');
      const res = await compileTu({
        llvmModule: state.llvmModule,
        headers: state.headers,
        generatedH: state.generatedH,
        pchBytes: state.pchBytes,
        name: data.name,
        source: data.source,
        extraFlags: state.extraFlags,
        cxxVersion: state.cxxVersion,
      });
      // Transfer the compiled .o ArrayBuffer zero-copy back to the coordinator.
      const buf = res.objBytes.buffer.slice(
        res.objBytes.byteOffset,
        res.objBytes.byteOffset + res.objBytes.byteLength,
      );
      self.postMessage(
        {
          id: data.id,
          name: res.name,
          objBuffer: buf,
          durationMs: res.durationMs,
        },
        [buf],
      );
      return;
    }

    throw new Error(`unknown aot_worker command: ${data.cmd}`);
  } catch (err) {
    self.postMessage({
      id: data && data.id,
      error: (err && err.message) || String(err),
      stderr: (err && err.stderr) || '',
    });
  }
};
