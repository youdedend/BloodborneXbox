# Package artwork inputs

`bloodborne_photo.png` and `bloodborne_logo.png` are the reviewed photo and
replacement wordmark supplied for the launcher artwork. They are source inputs,
not package outputs; keep them beside `tools/make-assets.py` so a clean checkout
can reproduce the manifest images without external tools or network access.

The photo includes an older baked-in title. The generator removes its pale-gold
pixels only within the known title band, fills those short runs from neighboring
photo pixels, then composites the replacement wordmark in warm ivory-gold. The
UWP splash is the replacement wordmark alone on a 620x300 transparent canvas;
its transparent pixels reveal the manifest's `#09060A` background color.

Run `python3 tools/make-assets.py` to regenerate the six base images and their
six 2x resource-qualified variants under `xbox/Assets/`, or
`python3 tools/make-assets.py --check` to verify source files, dimensions,
transparency, and pixel-for-pixel output without rewriting files. Each scale-200
image is rendered directly from the original photo/logo inputs, not enlarged from
its 1x counterpart.
