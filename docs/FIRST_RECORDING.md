# Your first recording: from a browser switch to a WAV file

The recorder is a small computer built for one job. Its main chip, the **SL6801**, reads the microphones and buttons, drives the display, and talks to the memory card. The program running on that chip is called **firmware**. `open_fw` is a replacement for the factory program, not a phone app that controls it.

## Make a recording without a recorder

You need a copy of this repository, Python 3 and a modern browser. You don’t need a C compiler, a physical recorder or microphone permission.

1. In a terminal, open the repository folder (the one containing `web_emu`) and run:

   ```sh
   python3 web_emu/serve.py --open
   ```

   If a tab doesn’t open, visit `http://127.0.0.1:8080/`. Use the server rather than opening `index.html` directly: it sends the headers the browser needs so the page and its background worker can share memory.
2. Wait for the recorder’s Home screen. In **Virtual Hardware → Mic Input**, choose **Simulated Voice**. The emulator will supply the sound; you can decline a microphone prompt.
3. Flip the **REC** switch on the picture of the recorder (or press **R**). Watch the recording time and the colored sound display. After a few seconds, flip **REC** off.
4. Click **Refresh** under **Virtual microSD (exFAT)**. Look for a new file such as `REC_0001.wav`. That’s your recording; `cassini-final-moments.wav` is the example that came with the demo. When you’re done, press **Ctrl+C** in the terminal to stop the server.

## Who made the file: JavaScript or C?

**The C firmware made it.** The page provides the switch, sound source, and a block of memory that acts like a card. Inside a [Web Worker](../web_emu/worker.js), the browser runs a copy of the firmware compiled to WebAssembly. Python just serves files; it doesn’t handle a “start recording” request. On the physical recorder, the same recording code gets its inputs from electronic components instead.

![The same C recorder produces a WAV in both cases: browser controls feed a WebAssembly build with a virtual card; physical controls feed the chip with a real microSD card.](assets/recording-paths.svg)

| What you saw | What happens on the recorder |
| --- | --- |
| **REC** switches on | The [input driver](../open_fw/src/keys.c) reads the voltage on a chip pin. The [application](../open_fw/src/main.c) sees the switch state and asks the recorder to start. In the demo, JavaScript supplies the switch state instead of a voltage. |
| Sound arrives continuously | A converter measures the microphone signal 16,000 times a second per channel. A hardware feature called **direct memory access (DMA)** fills buffers with these numbers, so the processor doesn’t have to copy each sample itself. The [capture driver](../open_fw/src/audio_dma.c) hands off blocks for processing. |
| The timer and sound display update | One processor core (**CPU0**) handles the audio and writes the file. It publishes a snapshot for the other core (**CPU1**) to draw. Think of the screen as a view of application state: the renderer doesn’t open the WAV to find out what to show. |
| A WAV appears on the card | The [recorder](../open_fw/src/recorder.c) appends blocks of samples to `/record/REC_….wav` and updates the file length as it goes. Turning **REC** off finalizes it. **WAV** describes the audio file’s contents; **exFAT** is the filesystem that lets the device and your computer find that file by name. |

## Where would you make a change?

- **Change the controls around the simulated recorder:** Start in [`web_emu/index.html`](../web_emu/index.html) and [`app.js`](../web_emu/app.js). Reload the tab to see a change. Those controls belong to the demo; they won’t appear on the device.
- **Change what appears *inside* the tiny screen:** That isn’t HTML. The firmware uses **LVGL**, a C library that lays out widgets and draws pixels. [`ui_screens.c`](../open_fw/src/ui/ui_screens.c) puts the application state into the widgets. See the [UI guide](LVGL_ARCHITECTURE.md) for layouts and the [build instructions](../README.md#build-and-test-without-a-device) before rebuilding the browser image with `make -C open_fw wasm`.
- **Follow the recording code:** Start at `recorder_start`, `recorder_poll` and `recorder_stop` in [`recorder.c`](../open_fw/src/recorder.c). They correspond to the three moments you just observed: open the file, process arriving sound, close the file. The [firmware source map](../open_fw/README.md#directory-structure) shows where playback and storage live too.

**Building is not flashing.** Building produces a program on your computer. Flashing writes a program to the recorder’s *internal program storage*, not to the microSD card that holds the WAVs. Nothing in this walkthrough flashes a device. Stay with the browser for UI and file behavior; use the [emulator guide](EMULATOR_GUIDE.md) to choose other tests. A successful virtual recording doesn’t measure real microphone quality, battery life or Bluetooth performance.
