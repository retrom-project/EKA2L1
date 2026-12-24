// SPDX-License-Identifier: GPL-3.0-or-later
// WasmFS compatibility shim for the legacy Emscripten JS FS contract expected by
// eka2l1-host-v1 callers (isDir, isFile, truncating writeFile, and leak-free readFile).
if (typeof FS !== "undefined") {
  const utf8Encoder = new TextEncoder();
  const utf8Decoder = new TextDecoder();
  if (typeof FS.isDir !== "function") {
    FS.isDir = (mode) => (mode & 0o170000) === 0o040000;
  }
  if (typeof FS.isFile !== "function") {
    FS.isFile = (mode) => (mode & 0o170000) === 0o100000;
  }
  FS.writeFile = (path, data) => {
    const bytes = typeof data === "string"
      ? utf8Encoder.encode(data)
      : (data instanceof Uint8Array
        ? data
        : new Uint8Array(data.buffer, data.byteOffset, data.byteLength));
    const pathBytes = utf8Encoder.encode(path);
    const pathPtr = _malloc(pathBytes.length + 1);
    if (!pathPtr) {
      throw new FS.ErrnoError(48);
    }
    let dataPtr = 0;
    try {
      const pathBuf = new Uint8Array(wasmMemory.buffer, pathPtr, pathBytes.length + 1);
      pathBuf.set(pathBytes);
      pathBuf[pathBytes.length] = 0;
      if (bytes.length > 0) {
        dataPtr = _malloc(bytes.length);
        if (!dataPtr) {
          throw new FS.ErrnoError(48);
        }
        new Uint8Array(wasmMemory.buffer, dataPtr, bytes.length).set(bytes);
      }
      const rc = _eka2l1_web_fs_write_file(pathPtr, dataPtr, bytes.length);
      if (rc < 0) {
        throw new FS.ErrnoError(-rc);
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
