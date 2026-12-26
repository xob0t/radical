// Browser Web Worker pool for parallel ARMv7-A C++ compilation via aot_worker.js.
// Shares the compiled WebAssembly.Module and (when crossOriginIsolated) SharedArrayBuffer PCH
// across workers with zero-copy .o buffer transfers back to the coordinator.
'use strict';

import { recommendWorkerCount } from './aot_compile.js';

function maybeShareBuffer(bytes) {
  if (
    typeof SharedArrayBuffer !== 'undefined' &&
    globalThis.crossOriginIsolated === true
  ) {
    const sab = new SharedArrayBuffer(bytes.byteLength);
    new Uint8Array(sab).set(bytes);
    return new Uint8Array(sab);
  }
  return bytes;
}

/**
 * Creates a browser compile pool backed by `aot_worker.js` module workers.
 * Pass the returned object as `compilePool` to `buildVitaEboot()`.
 */
export function createBrowserCompilePool({
  llvmModule,
  headers,
  generatedH,
  extraFlags = [],
  cxxVersion = null,
  workerUrl = new URL('./aot_worker.js', import.meta.url),
  workerCount = recommendWorkerCount(),
  WorkerCtor = globalThis.Worker,
}) {
  if (typeof WorkerCtor !== 'function') {
    throw new Error('createBrowserCompilePool requires globalThis.Worker (browser environment)');
  }
  const count = Math.max(1, Math.floor(workerCount));
  const sharedGenH = maybeShareBuffer(generatedH);

  return {
    workerCount: count,

    async compileAll({ tus, pchBytes, onTuDone = null }) {
      const actualWorkers = Math.min(count, tus.length);
      const sharedPch = maybeShareBuffer(pchBytes);
      const workers = [];
      let nextMsgId = 1;

      function terminateAll() {
        for (const w of workers) {
          try {
            w.terminate();
          } catch {
            // ignore
          }
        }
        workers.length = 0;
      }

      try {
        // Boot and initialize all workers in parallel.
        await Promise.all(
          Array.from({ length: actualWorkers }, () => {
            const w = new WorkerCtor(workerUrl, { type: 'module' });
            workers.push(w);
            const id = nextMsgId++;
            return new Promise((resolve, reject) => {
              const onMsg = ({ data }) => {
                if (data.id !== id) return;
                w.removeEventListener('message', onMsg);
                w.removeEventListener('error', onErr);
                if (data.error) reject(new Error(data.error));
                else resolve();
              };
              const onErr = (ev) => {
                w.removeEventListener('message', onMsg);
                w.removeEventListener('error', onErr);
                reject(new Error(`aot_worker init crashed: ${ev.message || 'unknown error'}`));
              };
              w.addEventListener('message', onMsg);
              w.addEventListener('error', onErr);
              w.postMessage({
                id,
                cmd: 'init',
                llvmModule,
                headers,
                generatedH: sharedGenH,
                pchBytes: sharedPch,
                extraFlags,
                cxxVersion,
              });
            });
          }),
        );

        // Dynamic work-stealing queue across the initialized worker pool.
        let cursor = 0;
        let completed = 0;
        const results = new Array(tus.length);

        await Promise.all(
          workers.map(
            (w) =>
              new Promise((resolve, reject) => {
                let activeIdx = -1;
                let activeId = -1;

                const onErr = (ev) => {
                  cleanup();
                  reject(new Error(`aot_worker crashed: ${ev.message || 'unknown error'}`));
                };

                const onMsg = ({ data }) => {
                  if (data.id !== activeId) return;
                  if (data.error) {
                    cleanup();
                    const err = new Error(data.error);
                    err.stderr = data.stderr || '';
                    reject(err);
                    return;
                  }
                  results[activeIdx] = {
                    name: data.name,
                    objBytes: new Uint8Array(data.objBuffer),
                    durationMs: data.durationMs,
                  };
                  completed++;
                  if (typeof onTuDone === 'function') {
                    onTuDone(completed, tus.length, data.name);
                  }
                  dispatchNext();
                };

                function cleanup() {
                  w.removeEventListener('message', onMsg);
                  w.removeEventListener('error', onErr);
                }

                function dispatchNext() {
                  if (cursor >= tus.length) {
                    cleanup();
                    resolve();
                    return;
                  }
                  activeIdx = cursor++;
                  activeId = nextMsgId++;
                  const tu = tus[activeIdx];
                  w.postMessage({
                    id: activeId,
                    cmd: 'compile',
                    name: tu.name,
                    source: tu.bytes,
                  });
                }

                w.addEventListener('message', onMsg);
                w.addEventListener('error', onErr);
                dispatchNext();
              }),
          ),
        );

        return results;
      } finally {
        terminateAll();
      }
    },
  };
}
