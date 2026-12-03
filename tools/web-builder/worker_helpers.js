// Generic Pyodide Web Worker helpers for Radical browser VPK builders:
// fetching staged Python/base files, zero-copy WORKERFS per-role mounting, and RPC dispatch.
'use strict';

export async function downloadBytes(url, missingHint = '') {
  const response = await fetch(url, { cache: 'no-cache' });
  if (!response.ok) {
    const suffix = missingHint ? ` ${missingHint}` : '';
    throw new Error(`Could not download ${url} (HTTP ${response.status}).${suffix}`);
  }
  return new Uint8Array(await response.arrayBuffer());
}

export function createPyodideRunner({
  loadPyodide,
  packages = [],
  scripts = [],
  baseFiles = {},
  dirs = ['/py', '/base', '/out'],
  initCode = '',
  missingHint = '',
}) {
  let instancePromise = null;

  async function boot() {
    const py = await loadPyodide();
    if (packages.length) {
      const failed = [];
      await py.loadPackage(packages, {
        messageCallback() {},
        errorCallback: (m) => failed.push(m),
      });
      if (failed.length) {
        throw new Error(`Could not load builder packages. Check your connection and retry. (${failed[0]})`);
      }
    }
    for (const dir of dirs) py.FS.mkdirTree(dir);
    for (const url of scripts) {
      py.FS.writeFile('/py/' + url.split('/').pop(), await downloadBytes(url, missingHint));
    }
    for (const [name, url] of Object.entries(baseFiles)) {
      py.FS.writeFile('/base/' + name, await downloadBytes(url, missingHint));
    }
    if (initCode) py.runPython(initCode);
    return py;
  }

  return function ready() {
    instancePromise ??= boot().catch((e) => {
      instancePromise = null;
      throw e;
    });
    return instancePromise;
  };
}

export function mountFilesByRole(py, files, rootDir = '/game') {
  py.FS.mkdirTree(rootDir);
  const paths = {};
  for (const [role, file] of Object.entries(files)) {
    const dir = `${rootDir}/${role}`;
    if (py.FS.analyzePath(dir).exists) {
      try { py.FS.unmount(dir); } catch { /* not mounted */ }
    } else {
      py.FS.mkdirTree(dir);
    }
    py.FS.mount(py.FS.filesystems.WORKERFS, { files: [file] }, dir);
    paths[role] = `${dir}/${file.name}`;
  }
  return paths;
}

export function bindWorkerApi(api) {
  self.onmessage = async ({ data: { id, fn, args } }) => {
    try {
      const res = await api[fn](...(args || []));
      if (res && Array.isArray(res.transfer)) {
        const { transfer, ...payload } = res;
        self.postMessage({ id, result: payload }, transfer);
      } else {
        self.postMessage({ id, result: res });
      }
    } catch (e) {
      let failure = (e && e.message) || String(e);
      if (failure.includes('Traceback (most recent call last)')) {
        self.postMessage({ event: 'line', text: failure });
        failure = failure.trim().split('\n').pop();
      }
      self.postMessage({ id, failure });
    }
  };
}
