/*
 * Zirmeto OpenFW Browser Emulator — Main Thread UI, Canvas & Web Audio Controller
 *
 * Uses zero-allocation SharedArrayBuffer ring buffers for both browser microphone
 * capture (DMAC CH1) and stereo speaker playback (DMAC CH0) to avoid Web Audio
 * node/buffer churn and GC pressure during long sessions.
 *
 * SPDX-License-Identifier: MIT
 */
"use strict";

const $ = (id) => document.getElementById(id);

const canvas    = $("lcd");
const ctx       = canvas.getContext("2d", { alpha: false });
const imgData   = ctx.createImageData(160, 80);
const rgba32    = new Uint32Array(imgData.data.buffer);
const logEl     = $("uart-log");
const filesEl   = $("sd-files");
const statusEl  = $("emu-status");
const controls  = document.querySelector("main");

let worker      = null;
let ctrl        = null;
let sabFb       = null;
let sabMic      = null;
let sabDac      = null;
let sabFile     = null;
let lastFbVer   = -1;
let lastBl      = -1;
let lastPowerOff = -1;
let lastSpeaker = -1;

// Persistent zero-allocation Web Audio playback node
let audioCtx    = null;
let dacNode     = null;
let audioMuted  = false;
let dacFrac     = 0;
let dacPrevL    = 0;
let dacPrevR    = 0;
let dacCurL     = 0;
let dacCurR     = 0;
let dacHaveCur  = false;

// Live browser microphone state (default input source)
let micStream   = null;
let micNode     = null;
let micSource   = null;
let micZeroGain = null;
let recRequest  = 0;
let recording   = false;
let startTimer  = null;

function initDacNode() {
  if (!audioCtx || dacNode) return;
  dacNode = audioCtx.createScriptProcessor(2048, 0, 2);
  const inv = 1 / 32768;

  dacNode.onaudioprocess = (e) => {
    const outL = e.outputBuffer.getChannelData(0);
    const outR = e.outputBuffer.getChannelData(1);
    if (!ctrl || !sabDac) {
      outL.fill(0);
      outR.fill(0);
      return;
    }

    let rd = Atomics.load(ctrl, CTRL_DAC_RD) >>> 0;
    const wr = Atomics.load(ctrl, CTRL_DAC_WR) >>> 0;
    let avail = (wr - rd) >>> 0;
    if (avail > DAC_RING_FRAMES) {
      rd = wr;
      avail = 0;
    }

    const rate = Atomics.load(ctrl, CTRL_DAC_RATE);
    if (audioMuted || rate <= 0 || avail === 0) {
      if (audioMuted && avail > 0) {
        Atomics.store(ctrl, CTRL_DAC_RD, wr | 0);
      }
      outL.fill(0);
      outR.fill(0);
      dacFrac = 0;
      dacPrevL = 0;
      dacPrevR = 0;
      dacCurL = 0;
      dacCurR = 0;
      dacHaveCur = false;
      return;
    }

    // Keep playback latency tight if the browser paused callbacks (e.g. background tab)
    const maxLag = rate > 8000 ? rate : 16000;
    if (avail > maxLag) {
      const keep = rate >> 2;
      rd = (wr - keep) >>> 0;
      avail = keep;
      dacHaveCur = false;
      dacFrac = 0;
    }

    if (!dacHaveCur && avail > 0) {
      const idx0 = (rd & DAC_RING_MASK) << 1;
      dacCurL = sabDac[idx0] * inv;
      dacCurR = sabDac[idx0 + 1] * inv;
      dacPrevL = dacCurL;
      dacPrevR = dacCurR;
      rd = (rd + 1) >>> 0;
      avail--;
      dacHaveCur = true;
    }

    const step = rate / audioCtx.sampleRate;
    const n = outL.length;
    for (let i = 0; i < n; i++) {
      dacFrac += step;
      while (dacFrac >= 1) {
        dacFrac -= 1;
        if (avail > 0) {
          dacPrevL = dacCurL;
          dacPrevR = dacCurR;
          const idx = (rd & DAC_RING_MASK) << 1;
          dacCurL = sabDac[idx] * inv;
          dacCurR = sabDac[idx + 1] * inv;
          rd = (rd + 1) >>> 0;
          avail--;
        } else {
          dacPrevL = 0;
          dacPrevR = 0;
          dacCurL = 0;
          dacCurR = 0;
          dacHaveCur = false;
          dacFrac = 0;
          break;
        }
      }
      outL[i] = dacPrevL + (dacCurL - dacPrevL) * dacFrac;
      outR[i] = dacPrevR + (dacCurR - dacPrevR) * dacFrac;
    }

    Atomics.store(ctrl, CTRL_DAC_RD, rd | 0);
  };

  dacNode.connect(audioCtx.destination);
}

function ensureAudioCtx() {
  if (!audioCtx) {
    const AC = window.AudioContext || window.webkitAudioContext;
    if (AC) {
      audioCtx = new AC();
      initDacNode();
    }
  }
  if (audioCtx && audioCtx.state === "suspended") {
    audioCtx.resume().catch(() => {});
  }
}

function wakeWorker() {
  if (!ctrl) return;
  Atomics.add(ctrl, CTRL_WAKE_SEQ, 1);
  Atomics.notify(ctrl, CTRL_WAKE_SEQ);
}

// The six keys share one resistor ladder. Power has its own input. Give
// each tap and the gap before the next tap time to reach the debouncer.
const ladder = { queue: [], timer: 0 };
const power = { queue: [], timer: 0 };
const held = new Map();
const keyBindings = new Map();

function writeButton(btn, down) {
  btn.classList.toggle("active", down);
  if (!ctrl) return;
  if (btn.id === "btn-power") {
    Atomics.store(ctrl, CTRL_PWR_DOWN, down ? 1 : 0);
    Atomics.add(ctrl, CTRL_PWR_SEQ, 1);
  } else {
    Atomics.store(ctrl, CTRL_KEY_MASK, down ? 1 << Number(btn.dataset.keyBit) : 0);
  }
  wakeWorker();
}

function advanceButton(line) {
  const press = line.queue[0];
  if (line.timer || !press || (press.down && !press.released)) return;
  press.down = !press.down;
  writeButton(press.btn, press.down);
  if (!press.down) line.queue.shift();
  line.timer = setTimeout(() => {
    line.timer = 0;
    advanceButton(line);
  }, press.down ? 60 : 40);
}

function pressButton(btn) {
  if (held.has(btn) || controls.inert) return;
  ensureAudioCtx();
  const line = btn.id === "btn-power" ? power : ladder;
  const press = { btn, line, down: false, released: false };
  held.set(btn, press);
  line.queue.push(press);
  advanceButton(line);
}

function releaseButton(btn) {
  const press = held.get(btn);
  if (!press) return;
  held.delete(btn);
  press.released = true;
  advanceButton(press.line);
}

function releaseAllKeys() {
  keyBindings.clear();
  held.clear();
  for (const line of [ladder, power]) {
    clearTimeout(line.timer);
    line.timer = 0;
    if (line.queue[0]?.down) writeButton(line.queue[0].btn, false);
    line.queue.length = 0;
  }
}

function micStatus(text, state = "") {
  $("mic-status").textContent = text;
  $("mic-status").className = ("muted " + state).trim();
}

function inputHint() {
  micStatus($("audio-src").value === "mic"
    ? "The microphone turns on only when you press Record."
    : "Simulated voice uses no microphone.");
}

function releaseMic() {
  if (micNode) { micNode.onaudioprocess = null; micNode.disconnect(); micNode = null; }
  if (micZeroGain) { micZeroGain.disconnect(); micZeroGain = null; }
  if (micSource) { micSource.disconnect(); micSource = null; }
  if (micStream) { micStream.getTracks().forEach((t) => t.stop()); micStream = null; }
  if (ctrl) {
    Atomics.store(ctrl, CTRL_MIC_RD, Atomics.load(ctrl, CTRL_MIC_WR));
    // Keep an empty live ring until firmware stops to avoid a synthetic audio tail.
    if (!recording) Atomics.store(ctrl, CTRL_AUDIO_SRC, 0);
  }
}

async function setRecSwitch(on) {
  const request = ++recRequest;
  clearTimeout(startTimer);
  $("rec-switch").checked = on;
  $("rec-led").classList.toggle("on", on);
  updateCardButtons();
  $("rec-label").textContent = on ? "Cancel" : recording ? "Saving…" : "Record";
  if (!on) {
    if (ctrl) { Atomics.store(ctrl, CTRL_REC_SW, 0); wakeWorker(); }
    releaseMic();
    inputHint();
    return;
  }
  try {
    ensureAudioCtx();
    if ($("audio-src").value === "mic") {
      micStatus("Waiting for microphone access…");
      const stream = await navigator.mediaDevices.getUserMedia({
        audio: { echoCancellation: false, noiseSuppression: false, autoGainControl: false }
      });
      if (request !== recRequest) {
        stream.getTracks().forEach((track) => track.stop());
        return;
      }
      micStream = stream;
      stream.getAudioTracks()[0].addEventListener("ended", () => {
        if (micStream !== stream) return;
        setRecSwitch(false);
        micStatus("Microphone disconnected. Recording stopped.", "err");
      });
      connectBrowserMic();
    }
    micStatus("Starting recording…");
    Atomics.store(ctrl, CTRL_AUDIO_SRC, micStream ? 1 : 0);
    Atomics.store(ctrl, CTRL_REC_SW, 1);
    wakeWorker();
    startTimer = setTimeout(() => {
      if (request !== recRequest || recording) return;
      setRecSwitch(false);
      micStatus("Recording could not start. Check the recorder display.", "err");
    }, 4000);
  } catch (error) {
    if (request !== recRequest) return;
    setRecSwitch(false);
    appendLog("[EMU] " + error.message + "\n");
    micStatus("Microphone unavailable. Allow access or choose Simulated voice.", "err");
  }
}

function recordingChanged(active) {
  recording = active;
  updateCardButtons();
  if (active && $("rec-switch").checked) {
    clearTimeout(startTimer);
    $("rec-label").textContent = "Stop";
    micStatus(micStream ? "Recording from the browser microphone." : "Recording simulated voice.", "active");
  } else if (!active) {
    if ($("rec-switch").checked) {
      setRecSwitch(false);
      micStatus("Recording stopped. Check the recorder display.", "err");
    }
    $("rec-label").textContent = "Record";
    Atomics.store(ctrl, CTRL_AUDIO_SRC, 0);
    requestFileList();
  }
}

function appendLog(text) {
  logEl.textContent += text;
  if (logEl.textContent.length > 24000) {
    logEl.textContent = logEl.textContent.slice(-16000);
  }
  logEl.scrollTop = logEl.scrollHeight;
}

function renderFiles(files) {
  if (!files || files.length === 0) {
    filesEl.innerHTML = `<div class="muted">No audio files on virtual microSD yet.</div>`;
    return;
  }
  filesEl.innerHTML = "";
  for (const f of files) {
    const row = document.createElement("div");
    row.className = "file-row";
    const nameEl = document.createElement("span");
    nameEl.className = "file-name";
    nameEl.textContent = f.name;
    nameEl.title = f.name;
    const metaEl = document.createElement("span");
    metaEl.className = "file-meta";
    metaEl.textContent = f.size >= 1048576 ? (f.size / 1048576).toFixed(1) + " MiB"
      : (f.size / 1024).toFixed(1) + " KiB";
    const btn = document.createElement("button");
    btn.setAttribute("aria-label", "Download " + f.name);
    btn.type = "button";
    btn.textContent = "Download";
    btn.addEventListener("click", () => {
      enqueueFile({ name: f.name });
    });
    row.append(nameEl, metaEl, btn);
    filesEl.appendChild(row);
  }
}

function sanitizeSdFilename(rawName, usedSet) {
  let base = String(rawName || "").split(/[\\/]/).pop() || "";
  if (typeof base.normalize === "function") {
    base = base.normalize("NFKD").replace(/[\u0300-\u036f]/g, "");
  }
  base = base.replace(/[^\x20-\x7e]/g, "_").replace(/[\x00-\x1f\x7f/\\:*?"<>|]+/g, "_").replace(/^[.\s]+/, "").trim();
  const dot = base.lastIndexOf(".");
  if (dot <= 0) return null;
  const ext = base.slice(dot).toLowerCase();
  if (ext !== ".mp3" && ext !== ".m4a" && ext !== ".m4b" && ext !== ".wav" && ext !== ".cwx") return null;
  // exfat_create_file / exfat_replace_file take <= 30 ASCII chars total (26-char stem + 4-char ext)
  const maxStem = 30 - ext.length;
  let stem = base.slice(0, dot).replace(/[.\s]+$/, "") || "track";
  if (stem.length > maxStem) {
    stem = stem.slice(0, maxStem).replace(/[.\s]+$/, "") || "track";
  }
  let candidate = stem + ext;
  if (usedSet) {
    let seq = 2;
    while (usedSet.has(candidate.toLowerCase())) {
      const suffix = `_${seq++}`;
      const cut = Math.max(1, maxStem - suffix.length);
      const baseStem = stem.slice(0, cut).replace(/[.\s]+$/, "") || "t";
      candidate = baseStem + suffix + ext;
    }
    usedSet.add(candidate.toLowerCase());
  }
  return candidate;
}

// Only one request owns the shared file chunk. Read files in order so a
// multi-file import only needs enough memory for the current file.
const fileQueue = [];
function sdStatus(message, failed = false) {
  $("sd-status").textContent = message;
  $("sd-status").classList.toggle("err", failed);
  appendLog("[EMU] " + message + "\n");
}

function sendChunk(bytes) {
  sabFile.set(bytes);
  Atomics.store(ctrl, CTRL_FILE_BYTES, bytes.length);
  wakeWorker();
}

async function sendFile() {
  const item = fileQueue[0];
  updateCardButtons();
  if (!item) return;
  const { name, dir, file } = item;
  if (file) {
    sdStatus("Importing " + name + "…");
    try {
      item.bytes = new Uint8Array(await file.arrayBuffer());
    } catch (err) {
      finishFile("Unable to read " + name + ". " + err.message, true);
      return;
    }
  }
  sendChunk(new TextEncoder().encode(JSON.stringify({ name, dir, size: file?.size })));
}

function finishFile(message, failed = false) {
  fileQueue.shift();
  if (message) sdStatus(message, failed);
  sendFile();
}

function enqueueFile(item) {
  fileQueue.push(item);
  if (fileQueue.length === 1) sendFile();
}

function importFilesToSd(fileList) {
  const dir = $("sd-import-dir").value;
  const usedNames = new Set();
  for (const file of fileList) {
    const name = sanitizeSdFilename(file.name, usedNames);
    if (!name || !file.size || file.size > MAX_IMPORT_BYTES) {
      sdStatus("Skipped " + file.name + ". Choose a supported, nonempty file up to 28 MiB.", true);
      continue;
    }
    enqueueFile({ dir, name, file });
  }
}

function requestFileList() {
  if (!ctrl) return;
  Atomics.compareExchange(ctrl, CTRL_CMD, 0, 1);
  wakeWorker();
}

function connectBrowserMic() {
  micSource = audioCtx.createMediaStreamSource(micStream);
  micNode = audioCtx.createScriptProcessor(2048, 1, 1);
  const ratio = audioCtx.sampleRate / 16000;
  let fracPos = 0;

  micNode.onaudioprocess = (e) => {
    if (!ctrl || !sabMic) return;
    const input = e.inputBuffer.getChannelData(0);
    let wr = Atomics.load(ctrl, CTRL_MIC_WR) >>> 0;
    while (fracPos < input.length) {
      const idx = Math.floor(fracPos);
      const s = Math.max(-32767, Math.min(32767, Math.round(input[idx] * 32767)));
      sabMic[wr & MIC_RING_MASK] = s;
      wr = (wr + 1) >>> 0;
      fracPos += ratio;
    }
    fracPos -= input.length;
    Atomics.store(ctrl, CTRL_MIC_WR, wr | 0);
  };
  micSource.connect(micNode);
  // Keep ScriptProcessor alive without echoing mic to speakers
  micZeroGain = audioCtx.createGain();
  micZeroGain.gain.value = 0;
  micNode.connect(micZeroGain);
  micZeroGain.connect(audioCtx.destination);
}

function renderLoop() {
  if (ctrl && sabFb) {
    const fbVer = Atomics.load(ctrl, CTRL_FB_VER);
    const bl = Atomics.load(ctrl, CTRL_BACKLIGHT);
    const pwrOff = Atomics.load(ctrl, CTRL_POWERED_OFF);
    const spkPa = Atomics.load(ctrl, CTRL_SPEAKER_PA);

    if (bl !== lastBl || pwrOff !== lastPowerOff) {
      if (!controls.inert && pwrOff !== lastPowerOff) {
        statusEl.textContent = pwrOff ? "Powered off" : "Running";
        statusEl.classList.toggle("ok", !pwrOff);
      }
      $("ind-bl").textContent = pwrOff ? "Off" : bl + "%";
      $("lcd-off-overlay").classList.toggle("visible", !!pwrOff);
      lastPowerOff = pwrOff;
    }
    if (spkPa !== lastSpeaker) {
      $("ind-pa").textContent = spkPa ? "On" : "Off";
      $("ind-pa").classList.toggle("on", !!spkPa);
      lastSpeaker = spkPa;
    }

    if (fbVer !== lastFbVer || bl !== lastBl) {
      lastFbVer = fbVer;
      lastBl = bl;
      const scale = bl <= 0 ? 0 : (0.2 + 0.8 * (bl / 100));
      for (let i = 0; i < FB_PIXELS; i++) {
        const p = sabFb[i];
        let r = ((p >> 11) & 0x1f) * 255 / 31;
        let g = ((p >> 5) & 0x3f) * 255 / 63;
        let b = (p & 0x1f) * 255 / 31;
        r = (r * scale) | 0;
        g = (g * scale) | 0;
        b = (b * scale) | 0;
        rgba32[i] = (0xff << 24) | (b << 16) | (g << 8) | r;
      }
      ctx.putImageData(imgData, 0, 0);
    }
  }
  requestAnimationFrame(renderLoop);
}

function updateCardButtons() {
  const busy = recording || $("rec-switch").checked;
  $("rec-switch").disabled = recording && !$("rec-switch").checked;
  $("audio-src").disabled = busy;
  $("btn-reboot").disabled = busy;
  $("btn-wipe-sd").disabled = busy || fileQueue.length > 0;
}

function bindControls() {
  const keys = Array.from(document.querySelectorAll("[data-key-bit], #btn-power"));
  for (const btn of keys) {
    btn.addEventListener("pointerdown", (e) => {
      if (e.button !== 0) return;
      e.preventDefault();
      document.activeElement?.blur();
      btn.setPointerCapture(e.pointerId);
      pressButton(btn);
    });
    btn.addEventListener("lostpointercapture", () => releaseButton(btn));
    // Assistive technology can activate a button without a pointer or key.
    btn.addEventListener("click", (e) => {
      if (e.detail === 0) { pressButton(btn); releaseButton(btn); }
    });
  }

  $("rec-switch").addEventListener("change", (e) => setRecSwitch(e.target.checked));
  $("audio-src").addEventListener("change", inputHint);
  for (const [id, index] of [["hp-toggle", CTRL_HP_PLUG], ["usb-toggle", CTRL_VBUS]]) {
    $(id).addEventListener("change", (e) => {
      Atomics.store(ctrl, index, Number(e.target.checked));
      wakeWorker();
    });
  }
  $("vbat-slider").addEventListener("input", (e) => {
    const mv = Number(e.target.value);
    const volts = (mv / 1000).toFixed(2);
    $("vbat-val").textContent = volts + " V";
    e.target.setAttribute("aria-valuetext", volts + " volts");
    Atomics.store(ctrl, CTRL_VBAT_MV, mv);
    wakeWorker();
  });
  $("mute-toggle").addEventListener("change", (e) => {
    audioMuted = e.target.checked;
    if (!audioMuted) ensureAudioCtx();
  });

  $("btn-refresh-sd").addEventListener("click", requestFileList);
  const fileInput = $("sd-file-input");
  $("btn-import-sd").addEventListener("click", () => {
    fileInput.value = "";
    fileInput.click();
  });
  fileInput.addEventListener("change", () => importFilesToSd(fileInput.files));
  const dropzone = $("sd-dropzone");
  for (const name of ["dragenter", "dragover", "dragleave", "drop"]) {
    dropzone.addEventListener(name, (e) => {
      e.preventDefault();
      dropzone.classList.toggle("dragover", name === "dragenter" || name === "dragover");
      if (name === "drop") importFilesToSd(e.dataTransfer.files);
    });
  }
  $("btn-reboot").addEventListener("click", () => {
    releaseAllKeys();
    Atomics.store(ctrl, CTRL_CMD, 3);
    wakeWorker();
  });
  $("btn-wipe-sd").addEventListener("click", () => {
    if (!confirm("Reset the virtual microSD card? This deletes all recordings and imported files and restores the sample.")) return;
    releaseAllKeys();
    $("sd-status").textContent = "";
    Atomics.store(ctrl, CTRL_CMD, 4);
    wakeWorker();
    setTimeout(requestFileList, 1200);
  });
  $("btn-clear-log").addEventListener("click", () => { logEl.textContent = ""; });
  $("uart-log").parentElement.addEventListener("toggle", () => { logEl.scrollTop = logEl.scrollHeight; });

  const keyMap = new Map([
    ["ArrowLeft", 0], ["ArrowRight", 1], ["ArrowUp", 2], ["+", 2], ["=", 2],
    ["ArrowDown", 3], ["-", 3], ["b", 4], ["Delete", 4], ["Backspace", 4],
    ["Escape", 4], ["Enter", 5], ["o", 5], ["p", "power"], [" ", "power"]
  ]);
  window.addEventListener("keydown", (e) => {
    if (controls.inert || e.ctrlKey || e.metaKey || e.altKey || e.isComposing || e.defaultPrevented) return;
    const k = e.key.length === 1 ? e.key.toLowerCase() : e.key;
    // Keep native form navigation and Space/Enter activation intact.
    if (e.target.matches("select, input[type=range], pre")) return;
    let btn;
    if ((k === " " || k === "Enter") && e.target.matches("input, button, summary, a")) {
      if (!keys.includes(e.target)) return;
      btn = e.target;
    } else if (k === "r") {
      e.preventDefault();
      if (!e.repeat && !$("rec-switch").disabled) setRecSwitch(!$("rec-switch").checked);
      return;
    } else {
      const bit = keyMap.get(k);
      if (bit === undefined) return;
      btn = bit === "power" ? $("btn-power") : document.querySelector('[data-key-bit="' + bit + '"]');
    }
    e.preventDefault();
    if (e.repeat) return;
    keyBindings.set(e.code || k, btn);
    pressButton(btn);
  });
  window.addEventListener("keyup", (e) => {
    const code = e.code || e.key;
    const btn = keyBindings.get(code);
    if (!btn) return;
    keyBindings.delete(code);
    releaseButton(btn);
    e.preventDefault();
  });
  window.addEventListener("blur", releaseAllKeys);
  window.addEventListener("pagehide", (e) => {
    releaseAllKeys();
    setRecSwitch(false);
    if (e.persisted) return;
    if (worker) { worker.terminate(); worker = null; }
    if (dacNode) { dacNode.onaudioprocess = null; dacNode.disconnect(); dacNode = null; }
    if (audioCtx) { audioCtx.close().catch(() => {}); audioCtx = null; }
  });
}

function emulatorFailed(message) {
  controls.inert = true;
  releaseAllKeys();
  setRecSwitch(false);
  if (worker) { worker.terminate(); worker = null; }
  statusEl.textContent = "Emulator error";
  statusEl.className = "badge err";
  $("emu-alert").textContent = String(message || "The emulator stopped. Reload the page to try again.").split("\n")[0];
  $("emu-alert").hidden = false;
  appendLog("\n[ERROR] " + message + "\n");
}

async function start() {
  // On static hosts, registration can finish before the service worker is
  // active. Only reload when the next navigation can receive its headers.
  if (!window.crossOriginIsolated) {
    const sw = navigator.serviceWorker;
    const url = new URL("./coi-serviceworker.js", location.href);
    if (sw && location.protocol !== "file:" && sw.controller?.scriptURL !== url.href) {
      statusEl.textContent = "Preparing emulator…";
      let timeout;
      try {
        await sw.register(url);
        await Promise.race([
          sw.ready,
          new Promise((_, reject) => {
            timeout = setTimeout(() => reject(new Error("Service worker did not activate")), 10000);
          })
        ]);
        location.reload();
        return;
      } catch (err) {
        console.warn("Cross-origin isolation unavailable", err);
      } finally {
        clearTimeout(timeout);
      }
    }
    emulatorFailed("This page needs cross-origin isolation. From the project folder run python3 web_emu/serve.py and open the address it prints.");
    return;
  }

  const sab = new SharedArrayBuffer(SAB_TOTAL_BYTES);
  ctrl   = new Int32Array(sab, 0, 32);
  sabFb  = new Uint16Array(sab, FB_OFFSET_BYTES, FB_PIXELS);
  sabMic = new Int16Array(sab, MIC_OFFSET_BYTES, MIC_RING_SAMPLES);
  sabDac = new Int16Array(sab, DAC_OFFSET_BYTES, DAC_RING_FRAMES * 2);
  sabFile = new Uint8Array(sab, FILE_OFFSET_BYTES, FILE_CHUNK_BYTES);
  Atomics.store(ctrl, CTRL_VBAT_MV, 4020);

  worker = new Worker("./worker.js");
  worker.onerror = (error) => emulatorFailed(error.message);
  worker.onmessage = (ev) => {
    const msg = ev.data;
    if (msg.type === "ready") {
      bindControls();
      controls.inert = false;
      statusEl.textContent = "Running";
      statusEl.className = "badge ok";
      setTimeout(requestFileList, 1200);
    } else if (msg.type === "uart") {
      appendLog(msg.text);
    } else if (msg.type === "recording") {
      recordingChanged(msg.active);
    } else if (msg.type === "poweredOff") {
      recordingChanged(false);
    } else if (msg.type === "fileNext") {
      sendChunk(fileQueue[0].bytes.subarray(msg.offset, msg.offset + FILE_CHUNK_BYTES));
    } else if (msg.type === "importQueued") {
      sdStatus("Import queued. Stop playback or recording to continue.");
    } else if (msg.type === "fileExists") {
      const replace = confirm("Replace " + msg.path + " on the virtual microSD card? Cancel keeps the existing file.");
      Atomics.store(ctrl, CTRL_REPLACE, replace ? 1 : -1);
      wakeWorker();
    } else if (msg.type === "skipped") {
      finishFile("Kept the existing " + msg.name + ".");
    } else if (msg.type === "imported") {
      finishFile(msg.ok ? "Imported " + msg.name : "Import failed for " + msg.name + ". Check available space.", !msg.ok);
    } else if (msg.type === "files") {
      renderFiles(msg.files);
    } else if (msg.type === "fileData") {
      if (!msg.data.byteLength) {
        finishFile("Unable to download " + msg.name + ". Refresh the file list and try again.", true);
        return;
      }
      finishFile();
      const blob = new Blob([msg.data], { type: "application/octet-stream" });
      const url = URL.createObjectURL(blob);
      const a = document.createElement("a");
      a.href = url;
      a.download = String(msg.name || "recording.bin").split("/").pop();
      a.click();
      setTimeout(() => URL.revokeObjectURL(url), 5000);
    } else if (msg.type === "error") {
      emulatorFailed(msg.message);
    }
  };

  worker.postMessage({ type: "init", sab, wasmUrl: "./openfw.wasm" });
  requestAnimationFrame(renderLoop);
}

start().catch((err) => emulatorFailed(err.message));
