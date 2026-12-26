// Generic in-browser / Node.js PS Vita AOT compiler & packager for Radical.
// Compiles dn2cpp generated C++ -> ARMv7-A Cortex-A9 NEON Thumb-2 .o -> ELF -> VELF -> relpacked VELF -> eboot.bin
// using Radical's open-source llvm.wasm (clang++ + ld.lld), vita-elf-create.wasm, Prebuilt Engine SDK,
// tools/web-builder/wasi_vfs.js, tools/web-builder/relpack.js, and tools/web-builder/fself.js.
// Zero game-specific logic lives here.
'use strict';

import { WasiVfs } from './wasi_vfs.js';
import { packVelf } from './relpack.js';
import { makeFself } from './fself.js';

export class AotCompileError extends Error {
  constructor(message, { stage = null, exitCode = null, stderr = '' } = {}) {
    super(message);
    this.name = 'AotCompileError';
    this.stage = stage;
    this.exitCode = exitCode;
    this.stderr = stderr;
  }
}

// Exact Cortex-A9 NEON Thumb-2 hard-float Clang -cc1 flags matching hosts/vita/vita.clang.toolchain.cmake
// and runtime/dn2cpp/dn2cpp_vita.cmake.
export const VITA_CC1_FLAGS = Object.freeze([
  '-triple', 'thumbv7-unknown-none-eabihf',
  '-mrelocation-model', 'static',
  '-mframe-pointer=all',
  '-disable-free',
  '-clear-ast-before-backend',
  '-disable-llvm-verifier',
  '-discard-value-names',
  '-target-cpu', 'cortex-a9',
  '-target-feature', '+dsp',
  '-target-feature', '+vfp2',
  '-target-feature', '+vfp2sp',
  '-target-feature', '+vfp3',
  '-target-feature', '+vfp3d16',
  '-target-feature', '+vfp3d16sp',
  '-target-feature', '+vfp3sp',
  '-target-feature', '+fp64',
  '-target-feature', '+d32',
  '-target-feature', '+neon',
  '-target-feature', '-hwdiv',
  '-target-feature', '-hwdiv-arm',
  '-target-abi', 'aapcs',
  '-mfloat-abi', 'hard',
  '-fshort-enums',
  '-femulated-tls',
  '-O2',
  '-vectorize-loops',
  '-vectorize-slp',
  '-std=gnu++17',
  '-fgnuc-version=4.2.1',
  '-ffunction-sections',
  '-fdata-sections',
  '-relaxed-aliasing',
  '-fwrapv',
  '-ffp-contract=off',
  '-fno-rounding-math',
  '-ffp-exception-behavior=ignore',
  '-mconstructor-aliases',
  '-fcxx-exceptions',
  '-fexceptions',
  '-Wno-unused-variable',
  '-Wno-unused-but-set-variable',
  '-Wno-unused-function',
  '-D__vita__',
  '-DDN2CPP_USE_BOEHM_GC=1',
  '-DDN2CPP_NULL_CHECKS=1',
  '-DDN2CPP_ARITH_CHECKS=1',
  '-DGC_NOT_DLL=1',
  '-DGC_THREADS=1',
  '-DALL_INTERIOR_POINTERS=1',
  '-DNO_EXECUTE_PERMISSION=1',
  '-DGC_NO_THREADS_DISCOVERY=1',
  '-DIGNORE_DYNAMIC_LOADING=1',
  '-DGC_DONT_REGISTER_MAIN_STATIC_DATA=1',
  '-DGC_BUILTIN_ATOMIC=1',
  '-DNDEBUG',
]);

export const VITA_DEFAULT_WRAPS = Object.freeze([
  'abort',
  '_ZSt20__throw_system_errori',
  'sceKernelCreateThread',
  'GC_register_my_thread',
  'sceKernelCreateSema',
  'sceKernelDeleteSema',
  'sceKernelCreateMutex',
  'sceKernelDeleteMutex',
  'sceKernelCreateEventFlag',
  'sceKernelDeleteEventFlag',
  'pthread_mutex_init',
  'pthread_mutex_destroy',
  'pthread_cond_init',
  'pthread_cond_destroy',
  'sem_init',
  'sem_destroy',
]);

export const VITA_DEFAULT_STUB_LIBS = Object.freeze([
  'SceGxm_stub',
  'SceDisplay_stub',
  'SceCtrl_stub',
  'SceTouch_stub',
  'SceAudio_stub',
  'SceShaccCg_stub',
  'SceSysmodule_stub',
  'SceAppUtil_stub',
  'SceAppMgr_stub',
  'ScePower_stub',
  'SceCommonDialog_stub',
  'SceNpTrophy_stub_weak',
  'SceNpManager_stub_weak',
  'SceKernelDmacMgr_stub',
]);

export const VITA_DEFAULT_TAIL_LIBS = Object.freeze([
  'gcc',
  'c',
  'SceRtc_stub',
  'SceSysmem_stub',
  'SceKernelThreadMgr_stub',
  'SceKernelModulemgr_stub',
  'SceIofilemgr_stub',
  'SceProcessmgr_stub',
  'SceLibKernel_stub',
  'SceNet_stub',
  'SceNetCtl_stub',
  'SceSysmodule_stub',
]);

const TEXT_ENCODER = new TextEncoder();

function toBytes(input) {
  if (input instanceof Uint8Array) return input;
  if (typeof input === 'string') return TEXT_ENCODER.encode(input);
  if (input instanceof ArrayBuffer) return new Uint8Array(input);
  if (typeof SharedArrayBuffer !== 'undefined' && input instanceof SharedArrayBuffer) {
    return new Uint8Array(input);
  }
  if (ArrayBuffer.isView(input)) {
    return new Uint8Array(input.buffer, input.byteOffset, input.byteLength);
  }
  throw new TypeError('expected Uint8Array, ArrayBuffer, SharedArrayBuffer, or string');
}

function normalizeMapEntries(fileMap) {
  if (fileMap instanceof Map) return fileMap.entries();
  if (Array.isArray(fileMap)) return fileMap;
  return Object.entries(fileMap || {});
}

function validateSafeRelPath(rawRel, label, stage = 'vfs') {
  if (typeof rawRel !== 'string' || !rawRel) {
    throw new AotCompileError(`${label}: empty relative path`, { stage });
  }
  if (rawRel.includes('\\') || rawRel.includes('\0')) {
    throw new AotCompileError(`${label}: disallowed path characters in ${JSON.stringify(rawRel)}`, { stage });
  }
  if (rawRel.startsWith('/') || rawRel.endsWith('/')) {
    throw new AotCompileError(`${label}: path must be canonical relative (${JSON.stringify(rawRel)})`, { stage });
  }
  const parts = rawRel.split('/');
  for (const part of parts) {
    if (!part || part === '.' || part === '..') {
      throw new AotCompileError(`${label}: unsafe path segment in ${JSON.stringify(rawRel)}`, { stage });
    }
  }
  return rawRel;
}

function validateFlatFilename(rawName, label, stage = 'vfs') {
  const rel = validateSafeRelPath(rawName, label, stage);
  const slash = rel.lastIndexOf('/');
  const base = slash >= 0 ? rel.slice(slash + 1) : rel;
  if (!base || base === '.' || base === '..') {
    throw new AotCompileError(`${label}: unsafe filename ${JSON.stringify(rawName)}`, { stage });
  }
  return base;
}

/**
 * Resolves the libstdc++ GCC version folder (e.g. `cxx/15.2.0`) from the header map when not
 * explicitly provided. Shared between PCH compilation and parallel worker compilation so both
 * stages always agree on include search paths.
 */
export function detectCxxVersion(headers, cxxVersion = null) {
  if (cxxVersion) return cxxVersion;
  for (const [rel] of normalizeMapEntries(headers)) {
    const m = /^(?:inc\/)?cxx\/([^/]+)\//.exec(rel);
    if (m) return m[1];
  }
  return null;
}

/**
 * Builds the Clang -cc1 include search arguments for Radical's packaged web-sdk header tree.
 * Auto-detects the libstdc++ GCC version folder (e.g. `cxx/15.2.0`) from the header map.
 */
export function buildVitaIncludeArgs(headers, { cxxVersion = null, srcDir = '/src', sdkIncDir = '/sdk/inc' } = {}) {
  const ver = detectCxxVersion(headers, cxxVersion);
  const args = [
    `-I${srcDir}`,
    `-I${sdkIncDir}/radical`,
    `-I${sdkIncDir}/dn2cpp`,
    `-I${sdkIncDir}/bdwgc`,
  ];
  if (ver) {
    args.push(
      '-isystem', `${sdkIncDir}/cxx/${ver}`,
      '-isystem', `${sdkIncDir}/cxx/${ver}/arm-vita-eabi`,
      '-isystem', `${sdkIncDir}/cxx/${ver}/backward`,
    );
  }
  args.push(
    '-isystem', `${sdkIncDir}/clang`,
    '-isystem', `${sdkIncDir}/vitasdk`,
  );
  return args;
}

/**
 * Mounts a file map (`Map<relPath, Uint8Array>` or plain object) read-only under `prefix`.
 * Validates every relative path (rejecting `..`/`.`/leading-slash escapes) and rejects
 * duplicate destination paths after optional `stripPrefix` normalization.
 */
export function mountReadOnlyTree(vfs, fileMap, prefix, stripPrefix = '') {
  const cleanPrefix = prefix.replace(/\/+$/, '');
  const seen = new Set();
  for (const [rawRel, data] of normalizeMapEntries(fileMap)) {
    const checked = validateSafeRelPath(String(rawRel), 'mountReadOnlyTree', 'vfs');
    let rel = checked;
    if (stripPrefix && rel.startsWith(stripPrefix)) {
      rel = rel.slice(stripPrefix.length);
      validateSafeRelPath(rel, 'mountReadOnlyTree', 'vfs');
    }
    const dest = `${cleanPrefix}/${rel}`;
    if (seen.has(dest)) {
      throw new AotCompileError(`mountReadOnlyTree: duplicate destination path ${JSON.stringify(dest)}`, {
        stage: 'vfs',
      });
    }
    seen.add(dest);
    vfs.addReadOnlyFile(dest, toBytes(data));
  }
}

/**
 * Sorts generated C++ TUs largest-first so parallel worker pools avoid straggler tail latency
 * (`generated.cpp` and large `generated_data_*.cpp` start immediately on worker 0/1).
 * Validates TU names and rejects duplicate flattened filenames.
 */
export function scheduleTus(cppFiles) {
  const list = [];
  const seenBase = new Set();
  for (const [rawName, source] of normalizeMapEntries(cppFiles)) {
    const rel = validateSafeRelPath(String(rawName), 'scheduleTus', 'compile');
    if (!rel.endsWith('.cpp')) continue;
    const base = validateFlatFilename(rel, 'scheduleTus', 'compile');
    if (seenBase.has(base)) {
      throw new AotCompileError(`scheduleTus: duplicate TU filename ${JSON.stringify(base)}`, {
        stage: 'compile',
      });
    }
    seenBase.add(base);
    const bytes = toBytes(source);
    list.push({ name: base, bytes, size: bytes.byteLength });
  }
  list.sort((a, b) => (b.size - a.size) || a.name.localeCompare(b.name));
  return list;
}

/**
 * Compiles `generated.h` once into a Clang precompiled header (`generated.h.pch`).
 */
export async function compilePch({
  llvmModule,
  headers,
  generatedH,
  extraFlags = [],
  cxxVersion = null,
}) {
  const includeArgs = buildVitaIncludeArgs(headers, { cxxVersion });
  const vfs = new WasiVfs({
    args: [
      'clang++', '-cc1',
      ...VITA_CC1_FLAGS,
      ...extraFlags,
      ...includeArgs,
      '-emit-pch',
      '-fno-pch-timestamp',
      '-o', '/pch/generated.h.pch',
      '-x', 'c++-header', '/src/generated.h',
    ],
  });
  mountReadOnlyTree(vfs, headers, '/sdk/inc', 'inc/');
  vfs.addReadOnlyFile('/src/generated.h', toBytes(generatedH));
  vfs.mkdirp('/pch');

  const t0 = performance.now();
  const inst = await WebAssembly.instantiate(llvmModule, vfs.getImports());
  const rc = vfs.run(inst);
  const durationMs = performance.now() - t0;
  const stderr = vfs.getStderrText();
  if (rc !== 0) {
    throw new AotCompileError(`PCH compilation failed (rc=${rc}): ${stderr.slice(0, 1200)}`, {
      stage: 'pch',
      exitCode: rc,
      stderr,
    });
  }
  return { pchBytes: vfs.readFile('/pch/generated.h.pch'), durationMs, stderr };
}

/**
 * Compiles one `generated*.cpp` translation unit to an ARMv7-A ELF object using the prebuilt PCH.
 */
export async function compileTu({
  llvmModule,
  headers,
  generatedH,
  pchBytes,
  name,
  source,
  extraFlags = [],
  cxxVersion = null,
}) {
  const safeName = validateFlatFilename(String(name), 'compileTu', 'compile');
  const includeArgs = buildVitaIncludeArgs(headers, { cxxVersion });
  const args = [
    'clang++', '-cc1',
    ...VITA_CC1_FLAGS,
    ...extraFlags,
    ...includeArgs,
  ];
  if (pchBytes) {
    args.push('-include-pch', '/pch/generated.h.pch', '-fno-validate-pch');
  }
  args.push('-emit-obj', '-o', `/out/${safeName}.o`, '-x', 'c++', `/src/${safeName}`);

  const vfs = new WasiVfs({ args });
  mountReadOnlyTree(vfs, headers, '/sdk/inc', 'inc/');
  if (generatedH) vfs.addReadOnlyFile('/src/generated.h', toBytes(generatedH));
  if (pchBytes) vfs.addReadOnlyFile('/pch/generated.h.pch', toBytes(pchBytes));
  vfs.addReadOnlyFile(`/src/${safeName}`, toBytes(source));
  vfs.mkdirp('/out');

  const t0 = performance.now();
  const inst = await WebAssembly.instantiate(llvmModule, vfs.getImports());
  const rc = vfs.run(inst);
  const durationMs = performance.now() - t0;
  const stderr = vfs.getStderrText();
  if (rc !== 0) {
    throw new AotCompileError(`Compile failed for ${safeName} (rc=${rc}): ${stderr.slice(0, 1200)}`, {
      stage: 'compile',
      exitCode: rc,
      stderr,
    });
  }
  return { name: safeName, objBytes: vfs.readFile(`/out/${safeName}.o`), durationMs, stderr };
}

/**
 * Constructs exact `ld.lld` arguments matching `hosts/vita/game.cmake` for pre-lowered Engine SDK links.
 */
export function buildVitaLinkArgs({
  objPaths,
  wraps = VITA_DEFAULT_WRAPS,
  stubLibs = VITA_DEFAULT_STUB_LIBS,
  tailLibs = VITA_DEFAULT_TAIL_LIBS,
  extraGroupLibs = [],
  preloweredObj = '/sdk/lib/radical_engine_prelowered.o',
  linkerScript = '/sdk/ld/vita_lld.ld',
  headroom = '0x10000',
  outPath = '/out/game.elf',
}) {
  const wrapArgs = [];
  for (const sym of wraps) {
    wrapArgs.push('--wrap', sym);
  }
  const args = [
    'ld.lld',
    '-m', 'armelf',
    '-T', linkerScript,
    '-mllvm', '-emulated-tls',
    '--emit-relocs',
    '--pic-veneer',
    '-z', 'nocopyreloc',
    '-z', 'norelro',
    '-z', 'nostart-stop-gc',
    '--gc-sections',
    `--defsym=__sce_headroom=${headroom}`,
    ...wrapArgs,
    '-L/sdk/lib',
    '/sdk/crt/crti.o',
    '/sdk/crt/crtbegin.o',
    '/sdk/crt/crt0.o',
    preloweredObj,
    '--start-group',
    ...objPaths,
    '/sdk/lib/libdn2cpp_vita_runtime.a',
    '/sdk/lib/libdn2cpp_vita_gc.a',
    ...extraGroupLibs,
    '--end-group',
  ];
  for (const lib of stubLibs) args.push(`-l${lib}`);
  args.push('-lstdc++', '-lm', '--whole-archive', '-lpthread', '--no-whole-archive');
  args.push('--start-group');
  for (const lib of tailLibs) args.push(`-l${lib}`);
  args.push('--end-group', '/sdk/crt/crtend.o', '/sdk/crt/crtn.o', '-o', outPath);
  return args;
}

/**
 * Links compiled game `.o` files against the Prebuilt Clang Engine SDK into a relocatable ARMv7 ELF.
 */
export async function linkVitaElf({
  llvmModule,
  sdkFiles,
  objects,
  linkOptions = {},
}) {
  const objPaths = [];
  const objEntries = [];
  const seenObj = new Set();
  for (const [name, data] of normalizeMapEntries(objects)) {
    const safeName = validateFlatFilename(String(name), 'linkVitaElf', 'link');
    const p = `/obj/${safeName}`;
    if (seenObj.has(p)) {
      throw new AotCompileError(`linkVitaElf: duplicate object filename ${JSON.stringify(safeName)}`, {
        stage: 'link',
      });
    }
    seenObj.add(p);
    objPaths.push(p);
    objEntries.push([p, toBytes(data)]);
  }
  objPaths.sort();

  const args = buildVitaLinkArgs({ objPaths, ...linkOptions });
  const vfs = new WasiVfs({ args });
  mountReadOnlyTree(vfs, sdkFiles, '/sdk');
  for (const [p, bytes] of objEntries) {
    vfs.addReadOnlyFile(p, bytes);
  }
  vfs.mkdirp('/out');

  const t0 = performance.now();
  const inst = await WebAssembly.instantiate(llvmModule, vfs.getImports());
  const rc = vfs.run(inst);
  const durationMs = performance.now() - t0;
  const stderr = vfs.getStderrText();
  if (rc !== 0) {
    throw new AotCompileError(`ld.lld link failed (rc=${rc}): ${stderr.slice(0, 1600)}`, {
      stage: 'link',
      exitCode: rc,
      stderr,
    });
  }
  const outPath = linkOptions.outPath || '/out/game.elf';
  return { elfBytes: vfs.readFile(outPath), durationMs, stderr };
}

/**
 * Runs Radical's MIT/BSD `vita-elf-create.wasm` on a linked ARMv7 ELF -> Vita `.velf`.
 */
export async function runVitaElfCreate({
  vitaElfCreateModule,
  elfBytes,
  elfName = 'radical_vita_game.elf',
}) {
  const safeName = validateFlatFilename(String(elfName), 'runVitaElfCreate', 'vita-elf-create');
  const vfs = new WasiVfs({
    args: ['vita-elf-create', `/${safeName}`, '/out.velf'],
  });
  vfs.addReadOnlyFile(`/${safeName}`, toBytes(elfBytes));

  const t0 = performance.now();
  const inst = await WebAssembly.instantiate(vitaElfCreateModule, vfs.getImports());
  const rc = vfs.run(inst);
  const durationMs = performance.now() - t0;
  const stderr = vfs.getStderrText();
  if (rc !== 0) {
    throw new AotCompileError(`vita-elf-create failed (rc=${rc}): ${stderr.slice(0, 1200)}`, {
      stage: 'vita-elf-create',
      exitCode: rc,
      stderr,
    });
  }
  return { velfBytes: vfs.readFile('/out.velf'), durationMs, stderr };
}

/**
 * Recommends a safe compile Web Worker count based on hardware threads & device memory.
 * Caps at 8 by default so multi-worker WASM Clang stays within ~3.1 GiB RSS on 8–16 GB desktops.
 */
export function recommendWorkerCount({
  hardwareConcurrency = (typeof navigator !== 'undefined' && navigator.hardwareConcurrency) || 4,
  deviceMemory = (typeof navigator !== 'undefined' && navigator.deviceMemory) || 8,
  maxWorkers = 8,
} = {}) {
  const cpuCap = Math.max(1, Math.min(Math.floor(hardwareConcurrency), maxWorkers));
  const memCap = Math.max(1, Math.floor(deviceMemory / 2));
  return Math.max(1, Math.min(cpuCap, memCap));
}

/**
 * Full generic C++ -> PS Vita `eboot.bin` pipeline:
 *   generated.h -> PCH -> parallel generated*.cpp -> ld.lld -> vita-elf-create.wasm -> relpack.js -> fself.js
 */
export async function buildVitaEboot({
  llvmModule,
  vitaElfCreateModule,
  headers,
  sdkFiles,
  generatedH,
  cppFiles,
  extraCcFlags = [],
  cxxVersion = null,
  linkOptions = {},
  elfName = 'radical_vita_game.elf',
  fselfOptions = {},
  compilePool = null,
  signal = null,
  onProgress = null,
}) {
  const emit = typeof onProgress === 'function' ? onProgress : () => {};
  const checkCancelled = (stage) => {
    if (signal && signal.aborted) {
      const msg = signal.reason instanceof Error
        ? signal.reason.message
        : (signal.reason ? String(signal.reason) : 'compilation cancelled');
      throw new AotCompileError(msg, { stage });
    }
  };

  checkCancelled('pch');
  const tStart = performance.now();
  const genHBytes = toBytes(generatedH);
  const resolvedCxxVersion = detectCxxVersion(headers, cxxVersion);
  if (
    compilePool &&
    compilePool.resolvedCxxVersion !== undefined &&
    compilePool.resolvedCxxVersion !== null &&
    resolvedCxxVersion !== null &&
    compilePool.resolvedCxxVersion !== resolvedCxxVersion
  ) {
    throw new AotCompileError(
      `compilePool cxxVersion (${compilePool.resolvedCxxVersion}) disagrees with resolved cxxVersion (${resolvedCxxVersion})`,
      { stage: 'pch' },
    );
  }

  emit({ stage: 'pch', fraction: 0.0, text: 'Building precompiled header (generated.h)...' });
  const pchRes = await compilePch({
    llvmModule,
    headers,
    generatedH: genHBytes,
    extraFlags: extraCcFlags,
    cxxVersion: resolvedCxxVersion,
  });

  checkCancelled('compile');
  const tus = scheduleTus(cppFiles);
  if (tus.length === 0) {
    throw new AotCompileError('no .cpp translation units provided', { stage: 'compile' });
  }

  emit({
    stage: 'compile',
    fraction: 0.08,
    text: `Compiling ${tus.length} C++ units...`,
    done: 0,
    total: tus.length,
  });

  const tCompile = performance.now();
  const objects = new Map();
  let compileCpuMs = 0;

  if (compilePool) {
    const compiled = await compilePool.compileAll({
      tus,
      pchBytes: pchRes.pchBytes,
      generatedH: genHBytes,
      extraFlags: extraCcFlags,
      cxxVersion: resolvedCxxVersion,
      signal,
      onTuDone: (done, total, tuName) => {
        emit({
          stage: 'compile',
          fraction: 0.08 + 0.72 * (done / total),
          text: `Compiling C++ (${done}/${total}): ${tuName}`,
          done,
          total,
        });
      },
    });
    for (const item of compiled) {
      objects.set(`${item.name}.o`, item.objBytes);
      compileCpuMs += item.durationMs || 0;
    }
  } else {
    let done = 0;
    for (const tu of tus) {
      checkCancelled('compile');
      const res = await compileTu({
        llvmModule,
        headers,
        generatedH: genHBytes,
        pchBytes: pchRes.pchBytes,
        name: tu.name,
        source: tu.bytes,
        extraFlags: extraCcFlags,
        cxxVersion: resolvedCxxVersion,
      });
      objects.set(`${res.name}.o`, res.objBytes);
      compileCpuMs += res.durationMs;
      done++;
      emit({
        stage: 'compile',
        fraction: 0.08 + 0.72 * (done / tus.length),
        text: `Compiling C++ (${done}/${tus.length}): ${tu.name}`,
        done,
        total: tus.length,
      });
    }
  }
  const compileWallMs = performance.now() - tCompile;

  checkCancelled('link');
  emit({ stage: 'link', fraction: 0.82, text: 'Linking ARMv7 executable (ld.lld)...' });
  const linkRes = await linkVitaElf({
    llvmModule,
    sdkFiles,
    objects,
    linkOptions,
  });

  checkCancelled('vita-elf-create');
  emit({ stage: 'velf', fraction: 0.88, text: 'Building Vita ELF (vita-elf-create)...' });
  const vecRes = await runVitaElfCreate({
    vitaElfCreateModule,
    elfBytes: linkRes.elfBytes,
    elfName,
  });

  checkCancelled('relpack');
  emit({ stage: 'relpack', fraction: 0.92, text: 'Packing Vita relocations...' });
  const tRp = performance.now();
  const rpRes = packVelf(vecRes.velfBytes);
  const relpackedVelfBytes = rpRes.bytes || rpRes;
  const relpackMs = performance.now() - tRp;

  checkCancelled('fself');
  emit({ stage: 'fself', fraction: 0.96, text: 'Packaging eboot.bin (FSELF)...' });
  const tFs = performance.now();
  const fselfRes = await makeFself(relpackedVelfBytes, {
    compressed: true,
    safe: true,
    ...fselfOptions,
  });
  const fselfMs = performance.now() - tFs;

  const totalMs = performance.now() - tStart;
  emit({ stage: 'done', fraction: 1.0, text: `Built eboot.bin (${(fselfRes.bytes.byteLength / 1048576).toFixed(2)} MiB)` });

  return {
    ebootBytes: fselfRes.bytes,
    velfBytes: vecRes.velfBytes,
    relpackedVelfBytes,
    stats: {
      tuCount: tus.length,
      pchBytes: pchRes.pchBytes.byteLength,
      pchMs: pchRes.durationMs,
      compileWallMs,
      compileCpuMs,
      elfBytes: linkRes.elfBytes.byteLength,
      linkMs: linkRes.durationMs,
      velfBytes: vecRes.velfBytes.byteLength,
      vitaElfCreateMs: vecRes.durationMs,
      relpackedVelfBytes: relpackedVelfBytes.byteLength,
      relpackMs,
      ebootBytes: fselfRes.bytes.byteLength,
      fselfMs,
      totalMs,
    },
  };
}
