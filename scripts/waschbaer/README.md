# App icon pipeline

`resources/images/waschbaer/logo_source.png` is the master raster (1254×1254).

1. `python3 vectorize.py logo_source.png <workdir>` snaps every pixel to a 5-colour palette, traces each colour layer with potrace and writes `layers.txt` (SVG groups) plus the `*.pbm` masks.
2. From `<workdir>`, `mkdir out && python3 make_assets.py` builds the SVGs (nanosvg-safe: paths, groups, transforms, rects only), PNGs, `.ico` and `.icns` that the app loads under their upstream file names.
3. Copy `out/*` to `resources/images/`.

Needs Pillow, potrace and rsvg-convert.
