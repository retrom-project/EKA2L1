#!/usr/bin/env node
// SPDX-License-Identifier: GPL-3.0-or-later
// Browser smoke & game runner (works standalone with Playwright in CI or with PLAYWRIGHT_BROWSER_HELPER).

import { spawn } from "node:child_process";
import fs from "node:fs";
import { createRequire } from "node:module";
import path from "node:path";
import process from "node:process";
import { fileURLToPath, pathToFileURL } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const repoRoot = path.resolve(__dirname, "..");

async function loadBrowserHelpers() {
  if (process.env.PLAYWRIGHT_BROWSER_HELPER) {
    return import(pathToFileURL(path.resolve(process.env.PLAYWRIGHT_BROWSER_HELPER)).href);
  }
  const require = createRequire(import.meta.url);
  const searchPaths = (process.env.NODE_PATH || "")
    .split(path.delimiter)
    .filter(Boolean);
  const resolved = searchPaths.length > 0
    ? require.resolve("playwright", { paths: searchPaths })
    : require.resolve("playwright");
  const { chromium } = require(resolved);
  return {
    async launchBrowser({ gpu = "auto" } = {}) {
      const args = [
        "--no-sandbox",
        "--autoplay-policy=no-user-gesture-required",
        "--enable-unsafe-swiftshader",
      ];
      if (gpu === "swiftshader") {
        args.push("--use-gl=angle", "--use-angle=swiftshader");
      }
      const browser = await chromium.launch({
        headless: true,
        args,
        ...(process.env.PLAYWRIGHT_CHROMIUM_EXECUTABLE_PATH
          ? { executablePath: process.env.PLAYWRIGHT_CHROMIUM_EXECUTABLE_PATH }
          : {}),
      });
      return {
        browser,
        gpuMode: gpu,
        hardwareAccelerated: gpu !== "swiftshader",
        async close() {
          await browser.close();
        },
      };
    },
    attachTelemetry(page) {
      const pageErrors = [];
      const consoleErrors = [];
      const httpErrors = [];
      page.on("pageerror", (err) => pageErrors.push(String(err)));
      page.on("console", (msg) => {
        if (msg.type() === "error") consoleErrors.push(msg.text());
      });
      page.on("response", (res) => {
        if (res.status() >= 400 && !res.url().includes("/favicon")) {
          httpErrors.push(`${res.status()} ${res.url()}`);
        }
      });
      return {
        getSummary() {
          return { pageErrors, consoleErrors, httpErrors };
        },
      };
    },
    async captureTarget(page, outputPath, { selector } = {}) {
      fs.mkdirSync(path.dirname(outputPath), { recursive: true });
      if (selector) {
        await page.locator(selector).first().screenshot({ path: outputPath });
      } else {
        await page.screenshot({ path: outputPath });
      }
      return { path: outputPath };
    },
  };
}

function parseArgs(argv) {
  const opts = {
    port: 18765,
    distDir: path.join(repoRoot, ".cache", "build-web", "src", "emu", "web"),
    fixturesDir: null,
    archive: null,
    rom: null,
    rpkg: null,
    sis: [],
    ngage: null,
    uid: 0,
    cpu: "ekalynx",
    durationMs: 4000,
    screenshot: null,
    gpu: "auto",
  };
  for (let i = 2; i < argv.length; i++) {
    const k = argv[i];
    const next = () => argv[++i];
    if (k === "--port") opts.port = Number(next());
    else if (k === "--dist-dir") opts.distDir = path.resolve(next());
    else if (k === "--fixtures-dir") opts.fixturesDir = path.resolve(next());
    else if (k === "--archive") opts.archive = next();
    else if (k === "--rom") opts.rom = next();
    else if (k === "--rpkg") opts.rpkg = next();
    else if (k === "--sis") opts.sis.push(next());
    else if (k === "--ngage") opts.ngage = next();
    else if (k === "--uid") opts.uid = Number(next());
    else if (k === "--cpu") opts.cpu = next();
    else if (k === "--duration-ms") opts.durationMs = Number(next());
    else if (k === "--screenshot") opts.screenshot = path.resolve(next());
    else if (k === "--gpu") opts.gpu = next();
    else throw new Error(`Unknown argument: ${k}`);
  }
  return opts;
}

function startServer(opts) {
  return new Promise((resolve, reject) => {
    const args = [
      path.join(__dirname, "serve.py"),
      "--host", "127.0.0.1",
      "--port", String(opts.port),
      "--web-dir", __dirname,
      "--dist-dir", opts.distDir,
    ];
    if (opts.fixturesDir) {
      args.push("--fixtures-dir", opts.fixturesDir);
    }
    const child = spawn("python3", args, { stdio: ["ignore", "pipe", "pipe"] });
    let resolved = false;
    let stderr = "";
    child.stdout.on("data", (chunk) => {
      const text = chunk.toString();
      if (!resolved && text.includes("listening on")) {
        resolved = true;
        resolve(child);
      }
    });
    child.stderr.on("data", (chunk) => {
      stderr += chunk.toString();
    });
    child.on("exit", (code) => {
      if (!resolved) {
        reject(new Error(`serve.py exited early (code=${code}): ${stderr}`));
      }
    });
  });
}

async function main() {
  const opts = parseArgs(process.argv);
  const wasmPath = path.join(opts.distDir, "eka2l1.wasm");
  if (!fs.existsSync(wasmPath)) {
    throw new Error(`Missing built WASM artifact: ${wasmPath}`);
  }

  const { attachTelemetry, captureTarget, launchBrowser } = await loadBrowserHelpers();
  const server = await startServer(opts);
  const session = await launchBrowser({ gpu: opts.gpu });
  try {
    const context = await session.browser.newContext({ viewport: { width: 1280, height: 860 } });
    const page = await context.newPage();
    const telemetry = attachTelemetry(page);

    const url = `http://127.0.0.1:${opts.port}/`;
    await page.goto(url, { waitUntil: "domcontentloaded" });

    // Wait for WASM module + pthreads + OffscreenCanvas WebGL2 ready event.
    await page.waitForFunction(() => Boolean(window.__eka2l1Test?.readyInfo), { timeout: 30000 });

    const smoke = await page.evaluate(async () => {
      const api = window.__eka2l1Test;
      const devices = await api.listDevices();
      const audioOk = await api.enableAudio();
      const stats = api.getStats();
      const preloaded = {
        spriteNormFrag: api.hasFile("/resources/sprite_norm.frag"),
        spriteMaskFrag: api.hasFile("/resources/sprite_mask.frag"),
        defaultBankSf2: api.hasFile("/resources/defaultbank.sf2"),
        avkonfepDll: api.hasFile("/patch/avkonfep_general.dll"),
        goommonitorDll: api.hasFile("/patch/goommonitor_general.dll"),
        scdvDll: api.hasFile("/patch/scdv_general.dll"),
        panicBlacklist: api.hasFile("/compat/panicBlackList.json"),
        panicJson: api.hasFile("/panic.json"),
        cjkFallbackFont: api.hasFile("/resources/fonts/DroidSansFallbackFull.ttf.gz"),
      };
      return {
        crossOriginIsolated: window.crossOriginIsolated,
        readyInfo: api.readyInfo,
        devices,
        audioOk,
        preloaded,
        stats,
      };
    });

    for (const [k, v] of Object.entries(smoke.preloaded)) {
      if (!v) {
        throw new Error(`Missing preloaded asset in MEMFS: ${k}`);
      }
    }

    if (!smoke.crossOriginIsolated) {
      throw new Error("crossOriginIsolated is false");
    }
    if (!smoke.stats?.initialized) {
      throw new Error("Core stats report initialized=false");
    }
    if (!smoke.stats?.glRenderer) {
      throw new Error("WebGL2 renderer string is empty");
    }
    if (!smoke.audioOk) {
      throw new Error("AudioWorklet failed to initialize");
    }

    let gameResult = null;
    if (opts.archive || opts.rom) {
      gameResult = await page.evaluate(async (cfg) => {
        const api = window.__eka2l1Test;
        const encPath = (p) => "/fixtures/" + p.split("/").map(encodeURIComponent).join("/");
        if (cfg.archive) {
          await api.installArchiveUrl(encPath(cfg.archive), "firmware.zip");
        } else if (cfg.rom) {
          await api.installRomUrl(
            encPath(cfg.rom),
            cfg.rpkg ? encPath(cfg.rpkg) : ""
          );
        }
        const booted = await api.bootDevice(0, cfg.cpu);
        for (let i = 0; i < cfg.sis.length; i++) {
          await api.installSisUrl(encPath(cfg.sis[i]), `game_${i}.sisx`, 1);
        }
        if (cfg.ngage) {
          await api.installNgageUrl(encPath(cfg.ngage), "card.zip");
        }
        const apps = await api.listApps();
        let launched = null;
        if (cfg.sis.length > 0 || cfg.ngage || cfg.uid !== 0) {
          launched = await api.launchApp(cfg.uid);
        }
        return { booted, appCount: apps.apps.length, launched };
      }, {
        archive: opts.archive,
        rom: opts.rom,
        rpkg: opts.rpkg,
        sis: opts.sis,
        ngage: opts.ngage,
        uid: opts.uid,
        cpu: opts.cpu,
      });

      await page.waitForTimeout(opts.durationMs);
      gameResult.afterStats = await page.evaluate(() => window.__eka2l1Test.getStats());
    }

    let shot = null;
    if (opts.screenshot) {
      shot = await captureTarget(page, opts.screenshot, { selector: opts.archive || opts.rom ? "#canvas" : undefined });
    }

    await page.evaluate(() => window.__eka2l1Test?.shutdown());
    await page.waitForFunction(
      () => window.__eka2l1Test?.events?.some((e) => e.type === "shutdown"),
      null,
      { timeout: 5000 }
    );
    const summary = telemetry.getSummary();

    const result = {
      gpuMode: session.gpuMode,
      hardwareAccelerated: session.hardwareAccelerated,
      smoke,
      gameResult,
      screenshot: shot,
      telemetry: summary,
    };
    console.log(JSON.stringify(result, null, 2));

    if (summary.pageErrors.length > 0 || summary.consoleErrors.length > 0 || summary.httpErrors.length > 0) {
      process.exitCode = 1;
    }
  } finally {
    await session.close();
    server.kill("SIGTERM");
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
