// SPDX-License-Identifier: GPL-3.0-or-later
// WasmFS compatibility shim for the legacy Emscripten JS FS contract expected by
// eka2l1-host-v1 callers (isDir, isFile, full writeFile semantics, leak-free readFile,
// error-throwing unlink, and case-folded directory cache invalidation).
if (typeof FS !== "undefined") {
  const utf8Encoder = new TextEncoder();
  const utf8Decoder = new TextDecoder();
  const WRITE_FLAG_MAP = {
    r: 0,
    "r+": 2,
    w: 577,
    "w+": 578,
    wx: 705,
    xw: 705,
    "wx+": 706,
    "xw+": 706,
    a: 1089,
    "a+": 1090,
    ax: 1217,
    xa: 1217,
    "ax+": 1218,
    "xa+": 1218,
  };
  const invalidateDirCache = () => {
    if (typeof _eka2l1_web_fs_invalidate_dir_cache === "function") {
      _eka2l1_web_fs_invalidate_dir_cache();
    }
  };
  const resolveWriteFlags = (flags) => {
    if (flags === undefined || flags === null) {
      return 577; // O_WRONLY | O_CREAT | O_TRUNC
    }
    if (typeof flags === "number") {
      return flags | 0;
    }
    if (typeof flags === "string" && Object.prototype.hasOwnProperty.call(WRITE_FLAG_MAP, flags)) {
      return WRITE_FLAG_MAP[flags];
    }
    throw new Error(`Unknown file open mode: ${flags}`);
  };
  const toBytes = (data) => {
    if (typeof data === "string") {
      return utf8Encoder.encode(data);
    }
    if (data instanceof Uint8Array) {
      return data.buffer === wasmMemory.buffer ? data.slice() : data;
    }
    if (ArrayBuffer.isView(data)) {
      const view = new Uint8Array(data.buffer, data.byteOffset, data.byteLength);
      return data.buffer === wasmMemory.buffer ? view.slice() : view;
    }
    if (data instanceof ArrayBuffer || (typeof SharedArrayBuffer !== "undefined" && data instanceof SharedArrayBuffer)) {
      const view = new Uint8Array(data);
      return data === wasmMemory.buffer ? view.slice() : view;
    }
    if (Array.isArray(data)) {
      return Uint8Array.from(data);
    }
    throw new TypeError("Unsupported data type for FS.writeFile");
  };

  if (typeof FS.isDir !== "function") {
    FS.isDir = (mode) => (mode & 0o170000) === 0o040000;
  }
  if (typeof FS.isFile !== "function") {
    FS.isFile = (mode) => (mode & 0o170000) === 0o100000;
  }

  if (typeof FS.mkdir === "function") {
    const origMkdir = FS.mkdir;
    FS.mkdir = (path, mode) => {
      const res = origMkdir(path, mode);
      invalidateDirCache();
      return res;
    };
  }
  if (typeof FS.mkdirTree === "function") {
    const origMkdirTree = FS.mkdirTree;
    FS.mkdirTree = (path, mode) => {
      const res = origMkdirTree(path, mode);
      invalidateDirCache();
      return res;
    };
  }
  if (typeof FS.rmdir === "function") {
    const origRmdir = FS.rmdir;
    FS.rmdir = (path) => {
      const res = origRmdir(path);
      invalidateDirCache();
      return res;
    };
  }
  if (typeof FS.unlink === "function") {
    const origUnlink = FS.unlink;
    FS.unlink = (path) => {
      const res = FS.handleError(origUnlink(path));
      invalidateDirCache();
      return res;
    };
  }
  if (typeof FS.rename === "function") {
    const origRename = FS.rename;
    FS.rename = (oldPath, newPath) => {
      const res = origRename(oldPath, newPath);
      invalidateDirCache();
      return res;
    };
  }

  FS.writeFile = (path, data, opts = {}) => {
    const bytes = toBytes(data);
    const openFlags = resolveWriteFlags(opts?.flags);
    const mode = typeof opts?.mode === "number" ? (opts.mode | 0) : 0o666;
    const pathBytes = utf8Encoder.encode(path);
    const pathPtr = _malloc(pathBytes.length + 1);
    if (!pathPtr) {
      throw new FS.ErrnoError(48);
    }
    const MAX_CHUNK = 4 * 1024 * 1024;
    const allocLen = Math.min(bytes.length, MAX_CHUNK);
    let dataPtr = 0;
    try {
      const pathBuf = new Uint8Array(wasmMemory.buffer, pathPtr, pathBytes.length + 1);
      pathBuf.set(pathBytes);
      pathBuf[pathBytes.length] = 0;
      if (allocLen > 0) {
        dataPtr = _malloc(allocLen);
        if (!dataPtr) {
          throw new FS.ErrnoError(48);
        }
      }
      if (bytes.length === 0) {
        const rc = _eka2l1_web_fs_write_file(pathPtr, 0, 0, openFlags, mode);
        if (rc < 0) {
          throw new FS.ErrnoError(-rc);
        }
      } else {
        // Stream large payloads (e.g. 120MB RPKG / 70MB ROM) in 4MB chunks to
        // avoid large transient heap allocations and memory.grow spikes.
        const appendFlags = (openFlags & ~512) | 1024; // clear O_TRUNC, set O_APPEND
        for (let offset = 0; offset < bytes.length; offset += MAX_CHUNK) {
          const chunkLen = Math.min(MAX_CHUNK, bytes.length - offset);
          new Uint8Array(wasmMemory.buffer, dataPtr, chunkLen).set(bytes.subarray(offset, offset + chunkLen));
          const rc = _eka2l1_web_fs_write_file(pathPtr, dataPtr, chunkLen, offset === 0 ? openFlags : appendFlags, mode);
          if (rc < 0) {
            throw new FS.ErrnoError(-rc);
          }
        }
      }
    } finally {
      if (dataPtr) {
        _free(dataPtr);
      }
      _free(pathPtr);
    }
  };
  FS.readFile = (path, opts = {}) => {
    const encoding = opts?.encoding ?? "binary";
    if (encoding !== "utf8" && encoding !== "binary") {
      throw new Error(`Invalid encoding type "${encoding}"`);
    }
    const pathBytes = utf8Encoder.encode(path);
    const pathPtr = _malloc(pathBytes.length + 1);
    const outPtr = _malloc(8);
    if (!pathPtr || !outPtr) {
      if (pathPtr) _free(pathPtr);
      if (outPtr) _free(outPtr);
      throw new FS.ErrnoError(48);
    }
    let bufPtr = 0;
    try {
      const pathBuf = new Uint8Array(wasmMemory.buffer, pathPtr, pathBytes.length + 1);
      pathBuf.set(pathBytes);
      pathBuf[pathBytes.length] = 0;
      const rc = _eka2l1_web_fs_read_file(pathPtr, outPtr, outPtr + 4);
      if (rc < 0) {
        throw new FS.ErrnoError(-rc);
      }
      const view32 = new Uint32Array(wasmMemory.buffer, outPtr, 2);
      bufPtr = view32[0];
      const len = view32[1];
      const copy = new Uint8Array(len);
      if (len > 0) {
        copy.set(new Uint8Array(wasmMemory.buffer, bufPtr, len));
      }
      return encoding === "utf8" ? utf8Decoder.decode(copy) : copy;
    } finally {
      if (bufPtr) {
        _free(bufPtr);
      }
      _free(outPtr);
      _free(pathPtr);
    }
  };
}
