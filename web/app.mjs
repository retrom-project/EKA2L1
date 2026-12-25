// SPDX-License-Identifier: GPL-3.0-or-later
import createEka2l1Module from "./dist/eka2l1.mjs";

const $ = (id) => document.getElementById(id);

const logBox = $("logBox");
const statusLine = $("statusLine");
const isolationBadge = $("isolationBadge");
const coreBadge = $("coreBadge");
const canvas = $("canvas");
const deviceSelect = $("deviceSelect");
const cpuSelect = $("cpuSelect");
const appListEl = $("appList");

let mod = null;
let ready = false;
let paused = false;
let userRotation = 0;
let lastApps = [];
let lastStats = null;
let pendingCommands = new Map();
let audioCtx = null;
let audioWorkletNode = null;
let audioSab = null;
let audioCtrl = null;
let audioSamples = null;
let audioScratchPtr = 0;
let audioPumpTimer = null;
const AUDIO_RING_CAPACITY = 8192; // stereo frames in JS->Worklet SAB
const AUDIO_CHUNK_FRAMES = 512;

const KEY_MAP = {
  ArrowUp: 16,
  KeyW: 16,
  ArrowDown: 17,
  KeyS: 17,
  ArrowLeft: 14,
  KeyA: 14,
  ArrowRight: 15,
  KeyD: 15,
  Enter: 167,
  Space: 167,
  KeyQ: 164,
  F1: 164,
  KeyE: 165,
  F2: 165,
  KeyM: 180,
  Backspace: 1,
  Escape: 4,
  Digit0: 48,
  Digit1: 49,
  Digit2: 50,
  Digit3: 51,
  Digit4: 52,
  Digit5: 53,
  Digit6: 54,
  Digit7: 55,
  Digit8: 56,
  Digit9: 57,
  Numpad0: 48,
  Numpad1: 49,
  Numpad2: 50,
  Numpad3: 51,
  Numpad4: 52,
  Numpad5: 53,
  Numpad6: 54,
  Numpad7: 55,
  Numpad8: 56,
  Numpad9: 57,
  NumpadMultiply: 133,
  Minus: 133,
  Equal: 127,
};

function appendLog(line, level = "info") {
  const ts = new Date().toISOString().slice(11, 23);
  const text = `[${ts}] [${level}] ${line}\n`;
  logBox.textContent += text;
  if (logBox.textContent.length > 60000) {
    logBox.textContent = logBox.textContent.slice(-45000);
  }
  logBox.scrollTop = logBox.scrollHeight;
}

function setStatus(text) {
  statusLine.textContent = text;
}

function formatMiB(bytes) {
  return `${(bytes / (1024 * 1024)).toFixed(1)} MiB`;
}

function sendCommand(invokeFn, label) {
  return new Promise((resolve, reject) => {
    if (!mod || !ready) {
      reject(new Error("Core is not initialized"));
      return;
    }
    const id = invokeFn() >>> 0;
    if (!id) {
      reject(new Error(`Failed to enqueue command: ${label}`));
      return;
    }
    pendingCommands.set(id, { resolve, reject, label });
    setStatus(`Running: ${label}...`);
  });
}

function writeFileToMemfs(path, bytes) {
  const parts = path.split("/").filter(Boolean);
  let cur = "";
  for (let i = 0; i < parts.length - 1; i++) {
    cur += "/" + parts[i];
    try {
      mod.FS.mkdir(cur);
    } catch (_) {}
  }
  mod.FS.writeFile(path, bytes);
}

async function uploadFileInput(file, targetDir = "/inbox") {
  const buf = new Uint8Array(await file.arrayBuffer());
  const safeName = file.name.replace(/[^a-zA-Z0-9._-]/g, "_");
  const fullPath = `${targetDir}/${safeName}`;
  writeFileToMemfs(fullPath, buf);
  appendLog(`Staged ${fullPath} (${formatMiB(buf.byteLength)})`);
  return fullPath;
}

async function fetchToMemfs(url, targetName) {
  const resp = await fetch(url);
  if (!resp.ok) {
    throw new Error(`Fetch ${url} failed: HTTP ${resp.status}`);
  }
  const buf = new Uint8Array(await resp.arrayBuffer());
  const fullPath = `/inbox/${targetName}`;
  writeFileToMemfs(fullPath, buf);
  appendLog(`Fetched ${url} -> ${fullPath} (${formatMiB(buf.byteLength)})`);
  return fullPath;
}

function renderDevices(data) {
  const devices = data?.devices || [];
  deviceSelect.innerHTML = "";
  if (devices.length === 0) {
    const opt = document.createElement("option");
    opt.value = "";
    opt.textContent = "(no devices installed)";
    deviceSelect.appendChild(opt);
    $("btnBoot").disabled = true;
    return;
  }
  for (const d of devices) {
    const opt = document.createElement("option");
    opt.value = String(d.index);
    opt.textContent = `[${d.index}] ${d.model || d.firmwareCode} (${d.firmwareCode}, epoc=${d.epocVer})`;
    deviceSelect.appendChild(opt);
  }
  if (typeof data.currentIndex === "number" && data.currentIndex >= 0 && data.currentIndex < devices.length) {
    deviceSelect.value = String(data.currentIndex);
  }
  $("btnBoot").disabled = false;
}

function renderApps(apps) {
  lastApps = apps || [];
  const showZ = $("chkShowRomApps").checked;
  const filtered = lastApps
    .filter((a) => (showZ ? true : a.drive !== "Z"))
    .sort((a, b) => (a.drive === "E" ? -1 : 1) - (b.drive === "E" ? -1 : 1) || a.name.localeCompare(b.name));

  appListEl.innerHTML = "";
  if (filtered.length === 0) {
    appListEl.innerHTML = `<div class="hint">No ${showZ ? "" : "user "}applications found yet.</div>`;
    return;
  }

  for (const app of filtered) {
    const row = document.createElement("div");
    row.className = "app-row";
    const left = document.createElement("div");
    left.innerHTML = `<div><strong>${app.name || app.uidHex}</strong></div><div class="app-meta">${app.drive}: · ${app.uidHex} · ${app.path}</div>`;
    const btn = document.createElement("button");
    btn.className = "primary";
    btn.textContent = "Launch";
    btn.addEventListener("click", () => launchApp(app.uid));
    row.appendChild(left);
    row.appendChild(btn);
    appListEl.appendChild(row);
  }
}

async function ensureAudioStarted() {
  if (audioCtx) {
    if (audioCtx.state === "suspended") {
      await audioCtx.resume();
    }
    return true;
  }
  if (!mod || !ready) {
    return false;
  }
  audioCtx = new AudioContext({ sampleRate: 48000, latencyHint: "interactive" });
  await audioCtx.audioWorklet.addModule("./audio-worklet.mjs");

  const headerBytes = 16;
  audioSab = new SharedArrayBuffer(headerBytes + AUDIO_RING_CAPACITY * 2 * 4);
  audioCtrl = new Int32Array(audioSab, 0, 4);
  Atomics.store(audioCtrl, 0, 0);
  Atomics.store(audioCtrl, 1, 0);
  Atomics.store(audioCtrl, 2, 0);
  Atomics.store(audioCtrl, 3, AUDIO_RING_CAPACITY);
  audioSamples = new Float32Array(audioSab, headerBytes, AUDIO_RING_CAPACITY * 2);

  audioWorkletNode = new AudioWorkletNode(audioCtx, "eka2l1-audio-processor", {
    numberOfInputs: 0,
    numberOfOutputs: 1,
    outputChannelCount: [2],
    processorOptions: { sab: audioSab },
  });
  audioWorkletNode.connect(audioCtx.destination);
  audioScratchPtr = mod._malloc(AUDIO_CHUNK_FRAMES * 2 * 4);

  audioPumpTimer = setInterval(() => {
    if (!mod || !audioCtrl || !audioScratchPtr) return;
    const writePos = Atomics.load(audioCtrl, 0);
    const readPos = Atomics.load(audioCtrl, 1);
    const used = (writePos - readPos) >>> 0;
    const free = AUDIO_RING_CAPACITY - used;
    if (free < AUDIO_CHUNK_FRAMES) return;

    const toPull = Math.min(free, AUDIO_CHUNK_FRAMES);
    const got = mod._eka2l1_web_audio_read(audioScratchPtr, toPull);
    if (got <= 0) return;

    const heapF32 = mod.HEAPF32;
    const base = audioScratchPtr >> 2;
    const mask = AUDIO_RING_CAPACITY - 1;
    for (let i = 0; i < got; i++) {
      const dst = ((writePos + i) & mask) * 2;
      audioSamples[dst] = heapF32[base + i * 2];
      audioSamples[dst + 1] = heapF32[base + i * 2 + 1];
    }
    Atomics.store(audioCtrl, 0, (writePos + got) | 0);
  }, 8);

  if (audioCtx.state === "suspended") {
    await audioCtx.resume();
  }
  $("btnAudio").textContent = "Audio Active";
  appendLog("WebAudio AudioWorklet started (48000 Hz stereo)");
  return true;
}

async function bootSelectedDevice(indexOverride = null, cpuOverride = null) {
  const index = indexOverride !== null ? indexOverride : Number(deviceSelect.value || 0);
  const cpu = cpuOverride || cpuSelect.value || "ekalynx";
  const res = await sendCommand(
    () => mod.ccall("eka2l1_web_boot_device", "number", ["number", "string"], [index, cpu]),
    `boot device #${index} (${cpu})`
  );
  appendLog(`Booted device ${res.model} (${res.firmwareCode}) with CPU=${res.cpuBackend}`);
  $("btnInstallSis").disabled = false;
  $("btnInstallNgage").disabled = false;
  $("btnRefreshApps").disabled = false;
  $("btnPause").disabled = false;
  $("btnRotate").disabled = false;
  const appRes = await sendCommand(() => mod._eka2l1_web_list_apps(), "list apps");
  renderApps(appRes.apps);
  return { device: res, apps: appRes.apps };
}

async function launchApp(uid) {
  const res = await sendCommand(() => mod._eka2l1_web_launch_app(uid >>> 0), `launch 0x${(uid >>> 0).toString(16)}`);
  appendLog(`Launched app 0x${(res.uid >>> 0).toString(16)} (thread=${res.threadId})`);
  $("btnStop").disabled = false;
  setStatus(`Running 0x${(res.uid >>> 0).toString(16)}`);
  return res;
}

function updateStatsUi() {
  if (!mod || !ready) return;
  try {
    const ptr = mod._eka2l1_web_get_stats_json();
    const s = JSON.parse(mod.UTF8ToString(ptr));
    lastStats = s;
    $("stCpu").textContent = s.cpuBackend || "-";
    $("stGpu").textContent = s.glRenderer || "-";
    $("stScreen").textContent = s.mounted
      ? `${s.firmwareCode || "?"} · ${s.screenWidth}x${s.screenHeight} @${s.screenRotation}°`
      : "Not booted";
    $("stFps").textContent = `${Number(s.fps || 0).toFixed(1)} FPS (${s.frames || 0} total)`;
    $("stFrameMs").textContent = `${Number(s.frameP50Ms || 0).toFixed(1)} / ${Number(s.frameP95Ms || 0).toFixed(1)} / ${Number(s.frameMaxMs || 0).toFixed(1)} ms`;
    const wasmBytes = mod.HEAP8 ? mod.HEAP8.buffer.byteLength : 0;
    $("stMem").textContent = `${formatMiB(s.guestCommittedBytes || 0)} / ${formatMiB(wasmBytes)}`;
    const ur = audioCtrl ? Atomics.load(audioCtrl, 2) : 0;
    $("stAudio").textContent = `${s.audio?.activeStreams || 0} str · ${s.audio?.producedFrames || 0} fr · UR=${ur}`;
    $("stTicks").textContent = String(s.loopTicks || 0);
  } catch (err) {
    appendLog(`Stats parse error: ${err.message}`, "error");
  }
}

function bindKeypadAndInput() {
  for (const btn of $("keypad").querySelectorAll("button[data-code]")) {
    const code = Number(btn.dataset.code);
    const down = (e) => {
      e.preventDefault();
      btn.classList.add("pressed");
      if (mod && ready) mod._eka2l1_web_key(code, 1);
    };
    const up = (e) => {
      e.preventDefault();
      btn.classList.remove("pressed");
      if (mod && ready) mod._eka2l1_web_key(code, 0);
    };
    btn.addEventListener("pointerdown", down);
    btn.addEventListener("pointerup", up);
    btn.addEventListener("pointerleave", up);
    btn.addEventListener("pointercancel", up);
  }

  const activeKeys = new Set();
  window.addEventListener("keydown", (e) => {
    if (e.target && ["INPUT", "SELECT", "TEXTAREA"].includes(e.target.tagName)) return;
    const code = KEY_MAP[e.code];
    if (code === undefined) return;
    e.preventDefault();
    if (!activeKeys.has(code)) {
      activeKeys.add(code);
      if (mod && ready) mod._eka2l1_web_key(code, 1);
    }
  });
  window.addEventListener("keyup", (e) => {
    const code = KEY_MAP[e.code];
    if (code === undefined) return;
    e.preventDefault();
    if (activeKeys.delete(code) && mod && ready) {
      mod._eka2l1_web_key(code, 0);
    }
  });

  // Touch / pointer forwarding onto guest screen coordinates for touch devices.
  let pointerDown = false;
  const mapPoint = (e) => {
    const rect = canvas.getBoundingClientRect();
    const sx = (lastStats?.screenWidth || canvas.width || 240) / Math.max(1, rect.width);
    const sy = (lastStats?.screenHeight || canvas.height || 320) / Math.max(1, rect.height);
    return {
      x: Math.round((e.clientX - rect.left) * sx),
      y: Math.round((e.clientY - rect.top) * sy),
    };
  };
  canvas.addEventListener("pointerdown", (e) => {
    if (!mod || !ready) return;
    pointerDown = true;
    canvas.setPointerCapture(e.pointerId);
    const pt = mapPoint(e);
    mod._eka2l1_web_touch(0, pt.x, pt.y, 0);
  });
  canvas.addEventListener("pointermove", (e) => {
    if (!pointerDown || !mod || !ready) return;
    const pt = mapPoint(e);
    mod._eka2l1_web_touch(0, pt.x, pt.y, 1);
  });
  const endTouch = (e) => {
    if (!pointerDown || !mod || !ready) return;
    pointerDown = false;
    const pt = mapPoint(e);
    mod._eka2l1_web_touch(0, pt.x, pt.y, 2);
  };
  canvas.addEventListener("pointerup", endTouch);
  canvas.addEventListener("pointercancel", endTouch);
}

function bindButtons() {
  $("btnInstallArchive").addEventListener("click", async () => {
    const file = $("fileArchive").files?.[0];
    if (!file) return appendLog("Select a firmware archive first", "warn");
    try {
      const path = await uploadFileInput(file);
      const data = await sendCommand(
        () => mod.ccall("eka2l1_web_install_archive", "number", ["string"], [path]),
        `install archive ${file.name}`
      );
      renderDevices(data);
      appendLog(`Archive installed; ${data.devices.length} device(s) available`);
      setStatus("Firmware installed");
    } catch (err) {
      appendLog(err.message, "error");
    }
  });

  $("btnInstallRom").addEventListener("click", async () => {
    const romFile = $("fileRom").files?.[0];
    const rpkgFile = $("fileRpkg").files?.[0];
    if (!romFile) return appendLog("Select a .rom file first", "warn");
    try {
      const romPath = await uploadFileInput(romFile);
      const rpkgPath = rpkgFile ? await uploadFileInput(rpkgFile) : "";
      const data = await sendCommand(
        () => mod.ccall("eka2l1_web_install_rom", "number", ["string", "string"], [romPath, rpkgPath]),
        `install ROM ${romFile.name}`
      );
      renderDevices(data);
      appendLog(`ROM installed; ${data.devices.length} device(s) available`);
      setStatus("Firmware installed");
    } catch (err) {
      appendLog(err.message, "error");
    }
  });

  $("btnBoot").addEventListener("click", async () => {
    try {
      await bootSelectedDevice();
    } catch (err) {
      appendLog(err.message, "error");
    }
  });

  $("btnInstallSis").addEventListener("click", async () => {
    const files = Array.from($("fileSis").files || []);
    if (files.length === 0) return appendLog("Select one or more .sis/.sisx files", "warn");
    const driveE = Number($("sisDrive").value || 1);
    try {
      let lastRes = null;
      for (const f of files) {
        const path = await uploadFileInput(f);
        lastRes = await sendCommand(
          () => mod.ccall("eka2l1_web_install_package", "number", ["string", "number"], [path, driveE]),
          `install ${f.name}`
        );
        appendLog(`Installed ${f.name}`);
      }
      if (lastRes) renderApps(lastRes.apps);
      setStatus("SIS installation finished");
    } catch (err) {
      appendLog(err.message, "error");
    }
  });

  $("btnInstallNgage").addEventListener("click", async () => {
    const file = $("fileNgage").files?.[0];
    if (!file) return appendLog("Select an N-Gage .zip/.7z card archive", "warn");
    try {
      const path = await uploadFileInput(file);
      const res = await sendCommand(
        () => mod.ccall("eka2l1_web_install_ngage_card", "number", ["string"], [path]),
        `install N-Gage card ${file.name}`
      );
      renderApps(res.apps);
      appendLog(`Installed N-Gage card ${file.name}`);
      setStatus("N-Gage card installed");
    } catch (err) {
      appendLog(err.message, "error");
    }
  });

  $("btnRefreshApps").addEventListener("click", async () => {
    try {
      const res = await sendCommand(() => mod._eka2l1_web_list_apps(), "list apps");
      renderApps(res.apps);
    } catch (err) {
      appendLog(err.message, "error");
    }
  });

  $("chkShowRomApps").addEventListener("change", () => renderApps(lastApps));

  $("btnPause").addEventListener("click", () => {
    paused = !paused;
    mod._eka2l1_web_set_paused(paused ? 1 : 0);
    $("btnPause").textContent = paused ? "Resume" : "Pause";
  });

  $("btnRotate").addEventListener("click", () => {
    userRotation = (userRotation + 90) % 360;
    mod._eka2l1_web_set_rotation(userRotation);
  });

  $("btnAudio").addEventListener("click", async () => {
    try {
      await ensureAudioStarted();
    } catch (err) {
      appendLog(`Audio init failed: ${err.message}`, "error");
    }
  });

  $("btnStop").addEventListener("click", async () => {
    try {
      await sendCommand(() => mod._eka2l1_web_stop_app(), "stop app");
      $("btnStop").disabled = true;
      setStatus("App stopped");
    } catch (err) {
      appendLog(err.message, "error");
    }
  });

  $("logFilter").addEventListener("change", () => {
    if (mod && ready) {
      mod.ccall("eka2l1_web_set_log_filter", null, ["string"], [$("logFilter").value]);
    }
  });

  $("btnClearLog").addEventListener("click", () => {
    logBox.textContent = "";
  });
}

async function initCore() {
  const coi = window.crossOriginIsolated === true;
  isolationBadge.textContent = coi ? "COI: isolated (SAB OK)" : "COI: NOT isolated";
  isolationBadge.className = `badge ${coi ? "ok" : "err"}`;
  if (!coi) {
    appendLog("crossOriginIsolated is false; pthreads/SharedArrayBuffer require COOP+COEP headers.", "error");
    return;
  }

  let readyResolve;
  const readyPromise = new Promise((res) => { readyResolve = res; });

  const coreEvents = [];

  mod = await createEka2l1Module({
    canvas,
    locateFile: (file) => `./dist/${file}`,
    print: (text) => appendLog(text, "stdout"),
    printErr: (text) => appendLog(text, "stderr"),
    onCoreEvent: (ev) => {
      coreEvents.push(ev);
      if (ev.type === "ready") {
        ready = true;
        coreBadge.textContent = `Core: ready (${ev.payload?.defaultCpu || "ekalynx"})`;
        coreBadge.className = "badge ok";
        $("btnInstallArchive").disabled = false;
        $("btnInstallRom").disabled = false;
        appendLog(`Core ready — GL: ${ev.payload?.glRenderer || "unknown"} (${ev.payload?.glVersion || ""})`);
        readyResolve(ev.payload);
      } else if (ev.type === "first-frame") {
        appendLog(`First guest frame presented: ${ev.payload.width}x${ev.payload.height}`);
      } else if (ev.type === "screen-mode") {
        const w = ev.payload?.width || 0;
        const h = ev.payload?.height || 0;
        if (w > 0 && h > 0) {
          canvas.style.width = `${w}px`;
          canvas.style.height = `${h}px`;
          canvas.style.aspectRatio = `${w} / ${h}`;
        }
        appendLog(`Screen mode: ${w}x${h} rot=${ev.payload.rotation}°`);
      } else if (ev.type === "app-exited") {
        appendLog(`App exited uid=0x${(ev.payload.uid >>> 0).toString(16)} type=${ev.payload.exitType} reason=${ev.payload.reason} cat=${ev.payload.category} ${ev.payload.description || ""}`, "warn");
        $("btnStop").disabled = true;
      } else if (ev.type === "dialog-open") {
        if (ev.payload.kind === "input") {
          const val = window.prompt("Symbian Text Input", ev.payload.initial || "");
          mod.ccall("eka2l1_web_dialog_reply_text", null, ["number", "string"], [ev.payload.id, val ?? ""]);
        } else if (ev.payload.kind === "yesno") {
          const ok = window.confirm(`${ev.payload.text || ""}\nOK=${ev.payload.button1 || "Yes"} / Cancel=${ev.payload.button2 || "No"}`);
          mod._eka2l1_web_dialog_reply_button(ev.payload.id, ok ? 0 : 1);
        }
      } else if (ev.type === "error") {
        appendLog(`Core error: ${ev.payload.message}`, "error");
      }
    },
    onCommandResult: (id, ok, payload) => {
      const pending = pendingCommands.get(id);
      if (!pending) return;
      pendingCommands.delete(id);
      if (ok) {
        pending.resolve(payload);
      } else {
        pending.reject(new Error(payload?.error || `${pending.label} failed (code=${payload?.code ?? "?"})`));
      }
    },
  });

  const ok = mod._eka2l1_web_init();
  if (!ok) {
    coreBadge.textContent = "Core: init failed";
    coreBadge.className = "badge err";
    throw new Error("eka2l1_web_init returned 0");
  }

  const readyInfo = await readyPromise;
  setInterval(updateStatsUi, 250);
  updateStatsUi();

  // Automation hook for Playwright / batch game verification.
  window.__eka2l1Test = {
    get readyInfo() { return readyInfo; },
    get events() { return coreEvents; },
    hasFile: (p) => {
      try { return Boolean(mod.FS.stat(p)); } catch (_) { return false; }
    },
    getStats: () => {
      const ptr = mod._eka2l1_web_get_stats_json();
      return JSON.parse(mod.UTF8ToString(ptr));
    },
    getFirmwareTrace: () => {
      const ptr = mod._eka2l1_web_get_firmware_trace_json();
      return JSON.parse(mod.UTF8ToString(ptr));
    },
    installArchiveUrl: async (url, name = "firmware.zip") => {
      const p = await fetchToMemfs(url, name);
      const data = await sendCommand(() => mod.ccall("eka2l1_web_install_archive", "number", ["string"], [p]), "install archive");
      renderDevices(data);
      return data;
    },
    installRomUrl: async (romUrl, rpkgUrl = "") => {
      const rp = await fetchToMemfs(romUrl, "device.rom");
      const kp = rpkgUrl ? await fetchToMemfs(rpkgUrl, "device.rpkg") : "";
      const data = await sendCommand(() => mod.ccall("eka2l1_web_install_rom", "number", ["string", "string"], [rp, kp]), "install rom");
      renderDevices(data);
      return data;
    },
    bootDevice: (index = 0, cpu = "ekalynx") => bootSelectedDevice(index, cpu),
    installSisUrl: async (url, name = "game.sis", driveE = 1) => {
      const p = await fetchToMemfs(url, name);
      const res = await sendCommand(() => mod.ccall("eka2l1_web_install_package", "number", ["string", "number"], [p, driveE]), "install sis");
      renderApps(res.apps);
      return res;
    },
    installNgageUrl: async (url, name = "card.zip") => {
      const p = await fetchToMemfs(url, name);
      const res = await sendCommand(() => mod.ccall("eka2l1_web_install_ngage_card", "number", ["string"], [p]), "install ngage");
      renderApps(res.apps);
      return res;
    },
    listDevices: () => sendCommand(() => mod._eka2l1_web_list_devices(), "list devices"),
    listApps: () => sendCommand(() => mod._eka2l1_web_list_apps(), "list apps"),
    launchApp: (uid = 0) => launchApp(uid),
    stopApp: () => sendCommand(() => mod._eka2l1_web_stop_app(), "stop app"),
    sendKey: (code, pressed) => mod._eka2l1_web_key(code, pressed ? 1 : 0),
    sendTouch: (id, x, y, action) => mod._eka2l1_web_touch(id, x, y, action),
    setRotation: (deg) => {
      userRotation = ((deg % 360) + 360) % 360;
      mod._eka2l1_web_set_rotation(userRotation);
    },
    enableAudio: () => ensureAudioStarted(),
    shutdown: () => {
      if (audioPumpTimer) clearInterval(audioPumpTimer);
      mod._eka2l1_web_shutdown();
    },
  };
}

bindKeypadAndInput();
bindButtons();
initCore().catch((err) => {
  appendLog(`Startup failed: ${err.stack || err.message}`, "error");
  coreBadge.textContent = "Core: error";
  coreBadge.className = "badge err";
});
