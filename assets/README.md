# Zirmeto recorder artwork

The [approved Pinecone pack](https://github.com/codemyriad/cassini-ux/tree/be9dc1e8947baeb80395e981c516d281be4f167e/brand/pinecone) provides the application icon, small display glyph and browser icons. Verify the pack with `sha256sum -c SHA256SUMS` before copying.

| Upstream | Local copy |
| --- | --- |
| `ios/zirmeto-icon-ios-1024.svg` | `assets/zirmeto-icon.svg` |
| `gnome/zirmeto-app-icon-symbolic.svg` | `assets/zirmeto-symbolic.svg` |
| `browser/icon-16.png` | `web_emu/zirmeto-16.png` |
| `browser/icon-32.png` | `web_emu/zirmeto.png` |
| `browser/icon-48.png` | `web_emu/zirmeto-48.png` |

OpenFW renders the original SVG at 144×45 px with tighter margins. The 37 px pinecone and the Noto Sans Medium wordmark sit above the progress bar on the 160×80 display. The README and stock patch use the smaller exports. From the repository root, render the OpenFW splash and the smaller stock firmware patch asset with Inkscape and ImageMagick.

```sh
inkscape assets/zirmeto-welcome.svg --export-area=8:6:110:38 --export-width=144 -o assets/zirmeto_welcome_144x45.png
inkscape assets/zirmeto-welcome.svg -o assets/zirmeto_welcome_112x44.png
magick assets/zirmeto_welcome_112x44.png -resize 80x40 -background '#110C08' -gravity center -extent 80x40 assets/zirmeto_welcome_80x40.png
```

The browser shows the 48 px icon at 44 px beside a medium 18 px system wordmark. For the tiny Settings and About labels, `python3 open_fw/tools/gen_lvgl_fonts.py` rasterizes the four-arc symbolic Pinecone into the built-in fonts using Inkscape. It needs no image decoder on the recorder.

## Colours

[`zirmeto-colors.json`](zirmeto-colors.json) is an exact copy of [Zirmeto tokens 2026-12-17.1](https://github.com/codemyriad/cassini-ux/blob/be9dc1e8947baeb80395e981c516d281be4f167e/brand/tokens.json). The generator uses only the roles each display needs. To update the pin, copy the tokens and artwork from one upstream commit, update the commit and hashes in [`zirmeto-brand.sha256`](zirmeto-brand.sha256), then regenerate and check the outputs. The check verifies all six upstream files offline.

```sh
python3 open_fw/tools/gen_eez_project.py
python3 open_fw/tools/gen_eez_project.py --check
make -C open_fw LOGS=1 wasm ui-gallery
```

The [display kit](../docs/UI_UX_DISPLAY_KIT.md#3-dark-mode-color-palette) explains the hardware mapping. The six [speaker defaults](../tools/openfw_cwx.py) and the bundled CWX sample are checked against the pin in `tools/test_tools.py`.
