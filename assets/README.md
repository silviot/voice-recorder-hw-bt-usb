# Zirmeto recorder artwork

The [approved pinecone pack](https://github.com/codemyriad/cassini-ux/tree/ef52995ab049277ea826d644725b4b27a4454de6/brand/pinecone) provides both source files. Verify the pack with `sha256sum -c SHA256SUMS` before copying.

| Upstream | Local copy |
| --- | --- |
| `ios/zirmeto-icon-ios-1024.svg` | `assets/zirmeto-icon.svg` |
| `browser/icon-32.png` | `web_emu/zirmeto.png` |

The recorder uses the square artwork at its original placement. The 44 px tile gives a 26 px pinecone next to the 18 px Noto Sans Medium wordmark. From the repository root, render the OpenFW splash and the smaller stock firmware patch asset with Inkscape and ImageMagick.

```sh
inkscape assets/zirmeto-welcome.svg -o assets/zirmeto_welcome_112x44.png
magick assets/zirmeto_welcome_112x44.png -resize 80x40 -background '#110C08' -gravity center -extent 80x40 assets/zirmeto_welcome_80x40.png
```
