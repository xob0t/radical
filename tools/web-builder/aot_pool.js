// Browser Web Worker pool for parallel ARMv7-A C++ compilation via aot_worker.js.
// Shares the compiled WebAssembly.Module and (when crossOriginIsolated) SharedArrayBuffer PCH
// across workers with zero-copy .o buffer transfers back to the coordinator.
'use strict';

import { AotCompileError, detectCxxVersion, recommendWorkerCount } from './aot_compile.js';

const TEXT_ENCODER = new TextEncoder();

function toUint8(input) {
  if (input instanceof Uint8Array) return input;
  if (typeof input === 'string') return TEXT_ENCODER.encode(input);
  if (input instanceof ArrayBuffer) return new Uint8Array(input);
  if (typeof SharedArrayBuffer !== 'undefined' && input instanceof SharedArrayBuffer) {
    return new Uint8Array(input);
  }
  if (ArrayBuffer.isView(input)) {
    return new Uint8Array(input.buffer, input.byteOffset, input.byteLength);
  }
  throw new TypeError('expected Uint8Array, ArrayBuffer, SharedArrayBuffer, ArrayBufferView, or string');
}

function maybeShareBuffer(input) {
  const bytes = toUint8(input);
  if (
    typeof SharedArrayBuffer !== 'undefined' &&
    globalThis.crossOriginIsolated === true
  ) {
    if (bytes.buffer instanceof SharedArrayBuffer && bytes.byteOffset === 0 && bytes.byteLength === bytes.buffer.byteLength) {
      return bytes;
    }
    const sab = new SharedArrayBuffer(bytes.byteLength);
    new Uint8Array(sab).set(bytes);
    return new Uint8Array(sab);
  }
  return bytes;
}

function bytesEqual(a, b) {
  if (a.byteLength !== b.byteLength) return false;
  for (let i = 0; i < a.byteLength; i++) {
    if (a[i] !== b[i]) return false;
  }
  return true;
}

function arraysEqual(a, b) {
  if (a.length !== b.length) return false;
  for (let i = 0; i < a.length; i++) {
    if (a[i] !== b[i]) return false;
  }
  return true;
}

function abortReason(signal) {
  if (signal && signal.reason instanceof Error) return signal.reason;
  const msg = signal && signal.reason ? String(signal.reason) : 'compilation cancelled';
  return new AotCompileError(msg, { stage: 'compile' });
}

/**
 * Creates a browser compile pool backed by `aot_worker.js` module workers.
 * Pass the returned object as `compilePool` to `buildVitaEboot()`.
 */
export function createBrowserCompilePool({
  llvmModule,
  headers,
  generatedH,
  extraFlags = null,
  cxxVersion = null,
  workerUrl = new URL('./aot_worker.js', import.meta.url),
  workerCount = recommendWorkerCount(),
  WorkerCtor = globalThis.Worker,
  initTimeoutMs = 60000,
  compileTimeoutMs = 180000,
}) {
  if (typeof WorkerCtor !== 'function') {
    throw new Error('createBrowserCompilePool requires globalThis.Worker (browser environment)');
  }
  if (!Number.isInteger(workerCount) || workerCount < 1) {
    throw new AotCompileError(`invalid workerCount: ${workerCount} (expected positive integer)`, {
      stage: 'compile',
    });
  }
  const count = workerCount;
  const sharedGenH = maybeShareBuffer(generatedH);
  const poolExtraFlags = extraFlags === null || extraFlags === undefined ? null : [...extraFlags];
  const poolExplicitCxxVersion = cxxVersion === undefined ? null : cxxVersion;
  const poolResolvedCxxVersion = detectCxxVersion(headers, poolExplicitCxxVersion);

  return {
    workerCount: count,
    resolvedCxxVersion: poolResolvedCxxVersion,

    async compileAll({
      tus,
      pchBytes,
      generatedH: callGeneratedH = null,
      extraFlags: callExtraFlags = null,
      cxxVersion: callCxxVersion = null,
      onTuDone = null,
      signal = null,
      initTimeoutMs: callInitTimeoutMs = initTimeoutMs,
      compileTimeoutMs: callCompileTimeoutMs = compileTimeoutMs,
    }) {
      if (signal && signal.aborted) {
        throw abortReason(signal);
      }

      if (callGeneratedH !== null && callGeneratedH !== undefined) {
        const callGenBytes = toUint8(callGeneratedH);
        if (!bytesEqual(sharedGenH, callGenBytes)) {
          throw new AotCompileError(
            'compilePool generatedH disagrees with buildVitaEboot generatedH (would diverge from PCH)',
            { stage: 'compile' },
          );
        }
      }

      const normCallFlags = callExtraFlags === null || callExtraFlags === undefined ? null : [...callExtraFlags];
      if (poolExtraFlags !== null && normCallFlags !== null && !arraysEqual(poolExtraFlags, normCallFlags)) {
        throw new AotCompileError(
          'compilePool extraFlags disagrees with buildVitaEboot extraCcFlags (would diverge from PCH)',
          { stage: 'compile' },
        );
      }
      if (
        callCxxVersion !== null &&
        callCxxVersion !== undefined &&
        poolResolvedCxxVersion !== null &&
        poolResolvedCxxVersion !== callCxxVersion
      ) {
        throw new AotCompileError(
          `compilePool cxxVersion (${poolResolvedCxxVersion}) disagrees with buildVitaEboot cxxVersion (${callCxxVersion})`,
          { stage: 'compile' },
        );
      }
      const effExtraFlags = normCallFlags ?? poolExtraFlags ?? [];
      const effCxxVersion = callCxxVersion ?? poolResolvedCxxVersion ?? null;

      if (!Array.isArray(tus) || tus.length === 0) {
        return [];
      }

      const actualWorkers = Math.min(count, tus.length);
      const sharedPch = maybeShareBuffer(pchBytes);
      const workers = [];
      const timers = new Set();
      let nextMsgId = 1;

      function clearAllTimers() {
        for (const t of timers) clearTimeout(t);
        timers.clear();
      }

      function addTimer(ms, onTimeout) {
        if (!Number.isFinite(ms) || ms <= 0) return null;
        const id = setTimeout(() => {
          timers.delete(id);
          onTimeout();
        }, ms);
        timers.add(id);
        return id;
      }

      function removeTimer(id) {
        if (id !== null && id !== undefined) {
          clearTimeout(id);
          timers.delete(id);
        }
      }

      function terminateAll() {
        clearAllTimers();
        for (const w of workers) {
          try {
            w.terminate();
          } catch {
            // ignore
          }
        }
        workers.length = 0;
      }

      return await new Promise((resolveOuter, rejectOuter) => {
        let settled = false;
        const onAbort = () => failAll(abortReason(signal));

        function cleanupOuter() {
          if (signal) {
            try {
              signal.removeEventListener('abort', onAbort);
            } catch {
              // ignore
            }
          }
          terminateAll();
        }

        function failAll(err) {
          if (settled) return;
          settled = true;
          cleanupOuter();
          rejectOuter(err instanceof Error ? err : new Error(String(err)));
        }

        function succeedAll(results) {
          if (settled) return;
          settled = true;
          cleanupOuter();
          resolveOuter(results);
        }

        if (signal) {
          if (signal.aborted) {
            failAll(abortReason(signal));
            return;
          }
          signal.addEventListener('abort', onAbort, { once: true });
        }

        // Phase 1: Boot and initialize all workers in parallel with immediate stop on settlement.
        const initPromises = [];
        for (let i = 0; i < actualWorkers; i++) {
          if (settled) break;
          let w;
          try {
            w = new WorkerCtor(workerUrl, { type: 'module' });
          } catch (err) {
            failAll(err);
            return;
          }
          if (settled) {
            try {
              w.terminate();
            } catch {
              // ignore
            }
            return;
          }
          workers.push(w);
          const id = nextMsgId++;
          initPromises.push(
            new Promise((resolveInit) => {
              let timerId = null;
              const cleanup = () => {
                removeTimer(timerId);
                w.removeEventListener('message', onMsg);
                w.removeEventListener('error', onErr);
                w.removeEventListener('messageerror', onMsgErr);
              };
              const onMsg = ({ data }) => {
                try {
                  if (settled) {
                    cleanup();
                    return;
                  }
                  if (!data || data.id !== id) return;
                  cleanup();
                  if (data.error) {
                    failAll(new AotCompileError(String(data.error), { stage: 'compile', stderr: data.stderr || '' }));
                  } else {
                    resolveInit();
                  }
                } catch (err) {
                  cleanup();
                  failAll(err);
                }
              };
              const onErr = (ev) => {
                cleanup();
                failAll(new AotCompileError(`aot_worker init crashed: ${(ev && ev.message) || 'unknown error'}`, { stage: 'compile' }));
              };
              const onMsgErr = () => {
                cleanup();
                failAll(new AotCompileError('aot_worker init messageerror (deserialization failed)', { stage: 'compile' }));
              };
              timerId = addTimer(callInitTimeoutMs, () => {
                cleanup();
                failAll(new AotCompileError(`aot_worker init timed out after ${callInitTimeoutMs} ms`, { stage: 'compile' }));
              });
              w.addEventListener('message', onMsg);
              w.addEventListener('error', onErr);
              w.addEventListener('messageerror', onMsgErr);
              try {
                w.postMessage({
                  id,
                  cmd: 'init',
                  llvmModule,
                  headers,
                  generatedH: sharedGenH,
                  pchBytes: sharedPch,
                  extraFlags: effExtraFlags,
                  cxxVersion: effCxxVersion,
                });
              } catch (err) {
                cleanup();
                failAll(err);
              }
            }),
          );
          if (settled) return;
        }
        if (settled) return;

        // Phase 2: Dynamic work-stealing queue across the initialized worker pool.
        Promise.all(initPromises).then(() => {
          if (settled) return;
          let cursor = 0;
          let completed = 0;
          let workersDone = 0;
          const pendingCallbacks = new Set();
          const results = new Array(tus.length);

          function maybeFinish() {
            if (settled) return;
            if (workersDone === workers.length && pendingCallbacks.size === 0) {
              succeedAll(results);
            }
          }

          for (const w of workers) {
            if (settled) break;
            let activeIdx = -1;
            let activeId = -1;
            let activeTimer = null;

            const cleanup = () => {
              removeTimer(activeTimer);
              activeTimer = null;
              w.removeEventListener('message', onMsg);
              w.removeEventListener('error', onErr);
              w.removeEventListener('messageerror', onMsgErr);
            };

            const onErr = (ev) => {
              cleanup();
              failAll(new AotCompileError(`aot_worker crashed: ${(ev && ev.message) || 'unknown error'}`, { stage: 'compile' }));
            };

            const onMsgErr = () => {
              cleanup();
              failAll(new AotCompileError('aot_worker compile messageerror (deserialization failed)', { stage: 'compile' }));
            };

            const dispatchNext = () => {
              try {
                if (settled) {
                  cleanup();
                  return;
                }
                if (cursor >= tus.length) {
                  cleanup();
                  workersDone++;
                  maybeFinish();
                  return;
                }
                activeIdx = cursor++;
                activeId = nextMsgId++;
                const tu = tus[activeIdx];
                removeTimer(activeTimer);
                activeTimer = addTimer(callCompileTimeoutMs, () => {
                  cleanup();
                  failAll(
                    new AotCompileError(
                      `aot_worker compile timed out for ${tu.name} after ${callCompileTimeoutMs} ms`,
                      { stage: 'compile' },
                    ),
                  );
                });
                w.postMessage({
                  id: activeId,
                  cmd: 'compile',
                  name: tu.name,
                  source: toUint8(tu.bytes),
                });
              } catch (err) {
                cleanup();
                failAll(err);
              }
            };

            const onMsg = ({ data }) => {
              try {
                if (settled) {
                  cleanup();
                  return;
                }
                if (!data || data.id !== activeId) return;
                removeTimer(activeTimer);
                activeTimer = null;
                if (data.error) {
                  cleanup();
                  failAll(
                    new AotCompileError(String(data.error), {
                      stage: 'compile',
                      stderr: data.stderr || '',
                    }),
                  );
                  return;
                }
                results[activeIdx] = {
                  name: data.name,
                  objBytes: toUint8(data.objBuffer),
                  durationMs: data.durationMs,
                };
                completed++;
                if (typeof onTuDone === 'function') {
                  const ret = onTuDone(completed, tus.length, data.name);
                  if (ret && typeof ret.then === 'function') {
                    const tracked = Promise.resolve(ret).then(
                      () => {
                        pendingCallbacks.delete(tracked);
                        maybeFinish();
                      },
                      (err) => {
                        pendingCallbacks.delete(tracked);
                        failAll(err);
                      },
                    );
                    pendingCallbacks.add(tracked);
                  }
                }
                dispatchNext();
              } catch (err) {
                cleanup();
                failAll(err);
              }
            };

            w.addEventListener('message', onMsg);
            w.addEventListener('error', onErr);
            w.addEventListener('messageerror', onMsgErr);
            dispatchNext();
          }
        }, failAll);
      });
    },
  };
}
