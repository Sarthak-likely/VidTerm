# Effects that render directly in Vidterminal

Use `vidterminal effects` for the full JSON catalog. It lists `video`, `audio`, and `overlay` effects separately, with defaults, ranges, required parameters and aliases. These effects run in Vidterminal's FFmpeg render path through the CLI, Python and MCP; they do **not** run FilmCraft. The optional `vidterminal filmcraft` workflow is separate.

FilmCraft's [public effect catalog](https://github.com/storytold/filmcraft#effects-and-motion) and its `effects.list` command were the reference for naming and coverage. These are independent FFmpeg-based implementations. In particular, kernels, color math and control values can differ from FilmCraft. They are not compatible with FilmCraft effect presets or keyframes.

| Area | Effects available locally |
|---|---|
| Blur and detail | Gaussian Blur, Directional Blur, Fast Box Blur, Camera Blur (soft-focus approximation), Unsharp Mask, Median, Find Edges, Emboss |
| Color | Brightness & Contrast, ProcAmp, Gamma Correction, Color Balance, Tint (maps black and white to selected colors), Color Pass, Channel Mix, RGB Curves, Levels, Vibrance, `.cube` LUTs |
| Stylize and geometry | Posterize, Posterize Time, Echo (successive-frame mix), Mosaic, Noise, Grid, Crop (fills the original canvas), Offset (wraps), Lens Distortion |
| Compositing | Ultra Key (basic chroma key, without FilmCraft-specific spill suppression), Color Key, Luma Key, plus selected blur, tint, and LUT effects on overlays |
| Audio | DeEsser, noise gate, single-band compressor, hard limiter, bandpass, notch, DeHummer, multitap delay, phaser, click remover, declip, bit-crush distortion, vocal enhancer, channel volume, balance, swap/fill channels, invert and mute |

The catalog also includes existing effects such as fade, grade, vignette, sharpening, audio EQ and denoise. Some filters depend on the installed FFmpeg build. The linked demo and tests use FFmpeg on Linux.

## Use in a `.film` storyboard

```film
scene "Interview" 4s
  video "interview.mp4" audio=true
  effect "Gaussian Blur" sigma=1.5
  effect rgb-curves master="0/0 0.4/0.55 1/1"
  effect lut file="looks/Daylight.cube" interp=tetrahedral
  overlay-video "green-screen.mp4" x=0.6 y=0.1 width=0.3
  overlay-fx "Ultra Key" color=#00ff00 similarity=0.16 blend=0.04
  sound "voice.wav"
  sound-fx "DeEsser" intensity=0.45
  sound-fx hard-limiter limit=0.85
```

- Use the catalog's kebab-case name or a supported display name in quotes. For example, `effect "Posterize Time" fps=6` holds frames without changing the output frame rate or project length.
- Effects run in order. `effect` affects the scene picture before titles; `overlay-fx` affects the most recent overlay; `sound-fx`, `voice-fx`, and `music-fx` affect their respective audio sources. Embedded video sound is kept or muted by the existing `video ... audio=` option; use `sound` for an independently filterable audio layer.
- RGB curves accept a named `preset` or channel points in quoted `x/y` pairs. Input and output are fractions from 0 to 1, and input coordinates must increase. Use `master`, `red`, `green` and/or `blue`.
- `.cube` files are local assets, resolved relative to the storyboard. Keyers use the already established overlay position, width, timing and opacity. Exact Ultra Key controls, track matte routing, arbitrary effect masks and animated effect parameters are not implemented here.

Try the effects on your own footage with `vidterminal effects` for the parameter catalog, or build a storyboard from `vidterminal template --format film` and add `effect`/`overlay-fx` lines.
