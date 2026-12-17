/* Browser regressions for the checked-in WASM image. See docs/EMULATOR_GUIDE.md.
 * Playwright runs a disposable browser with a synthetic media device.
 * SPDX-License-Identifier: MIT */
"use strict";

const assert = require("node:assert/strict");
const { spawn } = require("node:child_process");
const { once } = require("node:events");
const { readFileSync } = require("node:fs");
const path = require("node:path");
const { chromium } = require("playwright");

const web = path.resolve(__dirname, "../../web_emu");
const sample = "cassini-final-moments.wav";
const wav = readFileSync(path.join(web, "samples", sample));

async function download(page, name) {
  const downloaded = page.waitForEvent("download");
  await page.getByRole("button", { name: "Download " + name, exact: true }).click();
  const file = await downloaded;
  assert.equal(file.suggestedFilename(), path.basename(name));
  return readFileSync(await file.path());
}

async function serverAddress(server) {
  const [banner] = await once(server.stdout, "data");
  return banner.toString().match(/http:\/\/127\.0\.0\.1:\d+\//)[0];
}

async function checkStartup(browser, url) {
  const plain = spawn("python3", ["-u", "-m", "http.server", "0", "--bind", "127.0.0.1", "--directory", web]);
  const address = serverAddress(plain);
  const page = await browser.newPage();
  page.setDefaultTimeout(15000);
  try {
    let navigations = 0;
    page.on("framenavigated", () => { ++navigations; });
    await page.goto(await address);
    await page.waitForSelector(".file-row");
    assert.equal(await page.evaluate(() => crossOriginIsolated), true);
    assert.equal(navigations, 2);

    // The local server supplies COOP/COEP directly. Exercise its error UI
    // independently of the service worker on the other origin.
    await page.route("**/openfw.wasm", route => route.fulfill({ status: 404 }));
    await page.goto(url);
    await page.waitForSelector("#emu-alert");
    assert.match(await page.innerText("#emu-alert"), /openfw\.wasm.*404.*make -C open_fw wasm/);
    assert.equal(await page.locator("main").evaluate(el => el.inert), true);
    console.log("PASS static hosting, one isolation reload and missing firmware message");
  } finally {
    plain.kill();
    await page.close();
  }
}

async function exercise(page, url) {
  const errors = [];
  page.on("pageerror", e => errors.push(e.message));
  page.setDefaultTimeout(10000);
  await page.addInitScript(() => {
    const getMic = navigator.mediaDevices.getUserMedia.bind(navigator.mediaDevices);
    window.micCalls = 0;
    window.tracks = [];
    navigator.mediaDevices.getUserMedia = async options => {
      ++window.micCalls;
      if (window.deny) throw new DOMException("Test denial", "NotAllowedError");
      const stream = await getMic(options);
      window.tracks.push(...stream.getTracks());
      if (window.delay) await new Promise(resolve => { window.allow = resolve; });
      return stream;
    };
  });

  await page.goto(url);
  await page.waitForSelector(".file-row");
  for (const colorScheme of ["dark", "light"]) {
    await page.emulateMedia({ colorScheme });
    for (const width of [320, 390, 768, 951, 1360]) {
      await page.setViewportSize({ width, height: 900 });
      assert.equal(await page.evaluate(() => document.documentElement.scrollWidth), width);
      const screen = await page.locator("#lcd").boundingBox();
      assert.ok(Math.abs(screen.width - screen.height * 2) < 0.1);
      if (width === 390 || width === 1360) assert.equal(screen.width, width === 390 ? 320 : 480);
    }
    assert.equal(await page.locator(".rec-switch").evaluate(el => getComputedStyle(el).backgroundColor),
      "rgb(192, 28, 40)");
  }
  const hw = bit => page.locator('[data-key-bit="' + bit + '"]');
  const rec = page.locator("#rec-switch");
  const input = page.locator("#audio-src");
  const fileInput = page.locator("#sd-file-input");
  const waitForKeyUp = () => page.waitForFunction(() => ctrl[CTRL_KEY_MASK] === 0);
  const started = () => page.waitForFunction(() => recording && ctrl[CTRL_REC_SW] === 1);
  const stopped = () => page.waitForFunction(() => !recording && ctrl[CTRL_REC_SW] === 0);
  const noMic = async () => assert.equal(await page.evaluate(() => window.micCalls), 0);

  // Host inputs own Space and type-to-select. "Recordings" starts with the
  // recording shortcut and must never start a microphone session.
  await page.locator("#sd-import-dir").press("r");
  assert.equal(await page.inputValue("#sd-import-dir"), "/record");
  await noMic();
  await page.selectOption("#sd-import-dir", "/music/Imported/Tracks");
  await page.locator("#hp-toggle").press("Space");
  assert.deepEqual(await page.evaluate(() => [ctrl[CTRL_HP_PLUG], ctrl[CTRL_PWR_SEQ]]), [1, 0]);
  await page.locator("#hp-toggle").press("Space");
  // Playwright's double-click has no artificial delay between its two taps.
  await hw(5).dblclick();
  await page.waitForFunction(() => ctrl[CTRL_DAC_WR] > 0);
  await noMic();
  assert.deepEqual(await download(page, sample), wav);
  console.log("PASS appearance, focus, quick taps, sample playback and download");

  // A queued upload waits for the C firmware to declare an idle storage window.
  const testFile = { name: "roundtrip.wav", mimeType: "audio/wav", buffer: wav };
  await fileInput.setInputFiles(testFile);
  await page.locator("#sd-status").filter({ hasText: "Import queued." }).waitFor();
  await hw(4).click();
  await waitForKeyUp();
  await page.getByText("/music/Imported/Tracks/roundtrip.wav", { exact: true }).waitFor();
  assert.deepEqual(await download(page, "/music/Imported/Tracks/roundtrip.wav"), wav);
  for (const dir of ["/audiobooks/Imported/Book", "/record", "/record-ns"]) {
    await page.selectOption("#sd-import-dir", dir);
    await fileInput.setInputFiles(testFile);
    const name = dir === "/record" ? testFile.name : dir + "/" + testFile.name;
    await page.getByText(name, { exact: true }).waitFor();
    assert.deepEqual(await download(page, name), wav);
  }
  await noMic();
  console.log("PASS deferred import and byte-for-byte WAV round trips in all four folders");

  // The recorder's exFAT lookup is case-insensitive. A declined overwrite
  // must leave the previous bytes in place and release the import queue.
  const replacement = Buffer.from(wav);
  replacement[replacement.length - 1] ^= 1;
  const destination = "/record-ns/roundtrip.wav";
  let prompt;
  page.once("dialog", dialog => { prompt = dialog.message(); return dialog.dismiss(); });
  await fileInput.setInputFiles({ ...testFile, name: "ROUNDTRIP.WAV", buffer: replacement });
  await page.locator("#sd-status").filter({ hasText: "Kept the existing" }).waitFor();
  assert.match(prompt, /\/record-ns\/ROUNDTRIP\.wav/);
  assert.deepEqual(await download(page, destination), wav);
  page.once("dialog", dialog => dialog.accept());
  await fileInput.setInputFiles({ ...testFile, buffer: replacement });
  await page.locator("#sd-status").filter({ hasText: "Imported roundtrip.wav" }).waitFor();
  assert.deepEqual(await download(page, destination), replacement);
  console.log("PASS keep or replace an existing virtual file");

  await input.selectOption("synth");
  await rec.click();
  await started();
  assert.equal(await input.isDisabled(), true);
  assert.equal(await page.locator("#btn-wipe-sd").isDisabled(), true);
  assert.equal(await page.locator("#btn-reboot").isDisabled(), true);
  await page.waitForTimeout(1300);
  await page.keyboard.press("r");
  await stopped();
  await noMic();
  await page.locator(".file-name").filter({ hasText: /^REC_\d+\.wav$/i }).first().waitFor();
  const recordingName = await page.locator(".file-name").filter({ hasText: /^REC_\d+\.wav$/i }).first().textContent();
  const audio = await download(page, recordingName);
  assert.equal(audio.toString("ascii", 0, 4), "RIFF");
  assert.ok(audio.length > 16000);
  console.log("PASS simulated recording, automatic refresh and WAV download without microphone access");

  await input.selectOption("mic");
  await noMic();
  await page.evaluate(() => { window.deny = true; });
  await rec.click();
  await page.waitForSelector("#mic-status.err");
  await stopped();
  assert.equal(await rec.isChecked(), false);
  await page.evaluate(() => { window.deny = false; window.delay = true; });
  await rec.click();
  await page.waitForFunction(() => !!window.allow);
  await rec.click();
  await page.evaluate(() => { window.allow(); window.delay = false; });
  await page.waitForFunction(() => window.tracks[0].readyState === "ended");
  await stopped();
  await rec.click();
  await started();
  await page.waitForFunction(() => ctrl[CTRL_MIC_WR] > 0);
  await rec.click();
  await stopped();
  assert.ok(await page.evaluate(() => window.tracks.every(t => t.readyState === "ended")));
  console.log("PASS denied, cancelled and live microphone sessions");

  await page.keyboard.down("p");
  await page.getByText("Powered off", { exact: true }).waitFor();
  await page.keyboard.up("p");
  assert.equal(await page.locator("#emu-status.ok").count(), 0);
  await page.keyboard.press("p");
  await page.waitForSelector("#emu-status.ok");
  assert.deepEqual(await download(page, recordingName), audio);
  console.log("PASS power cycle retains the recorded WAV");

  await page.locator("#vbat-slider").press("Home");
  await page.waitForFunction(() => ctrl[CTRL_VBAT_MV] === 3400);
  await rec.click();
  await page.waitForSelector("#mic-status.err");
  await stopped();
  assert.ok(await page.evaluate(() => window.tracks.every(t => t.readyState === "ended")));
  console.log("PASS low battery releases the microphone and the record switch");

  page.once("dialog", dialog => dialog.dismiss());
  await page.click("#btn-wipe-sd");
  assert.deepEqual(await download(page, recordingName), audio);
  page.once("dialog", dialog => dialog.accept());
  await page.click("#btn-wipe-sd");
  await page.getByText(recordingName, { exact: true }).waitFor({ state: "detached" });
  assert.deepEqual(await download(page, sample), wav);
  assert.deepEqual(errors, []);
  console.log("PASS card reset requires confirmation and restores the sample");
}

(async () => {
  const server = spawn("python3", ["-u", path.join(web, "serve.py"), "--port", "0"]);
  let browser;
  try {
    const url = await serverAddress(server);
    browser = await chromium.launch({
      executablePath: process.env.CHROME_BIN || undefined,
      args: ["--use-fake-device-for-media-stream", "--use-fake-ui-for-media-stream", "--mute-audio"]
    });
    await checkStartup(browser, url);
    const page = await browser.newPage();
    try { await exercise(page, url); }
    catch (err) {
      console.error(await page.locator("#uart-log").textContent());
      throw err;
    }
  } finally {
    server.kill();
    if (browser) await browser.close();
  }
})().catch(err => { console.error(err); process.exitCode = 1; });
