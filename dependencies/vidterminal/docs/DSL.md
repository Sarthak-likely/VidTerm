# Vidterminal .film language

A `.film` file is a plain-text editing script. One command per line. Indentation is for readability; each `scene` starts a new shot. Blank lines and lines beginning with `#` are ignored. Quote text and paths with spaces. Use `"It's fine"` for apostrophes or `\"` for a double quote inside a quoted string. Timings accept seconds (`2`, `2.5s`) or milliseconds (`400ms`). The script describes a video; it does not execute code or accept shell commands.

```film
canvas 960x540
export 720p
lang en

scene "A trip to the Moon" 3s
  gradient #101827 #39376A
  transition fade 400ms

scene "Bonjour !"
  bg #133C45
  say "Bienvenue sur la Lune." lang=fr voice=F2
  voice-fx fade-out duration=150ms
```

## Before the first scene

| Command | Example / behavior |
|---|---|
| `canvas WIDTHxHEIGHT` | `canvas 960x540` (default `1280x720`) |
| `fps NUMBER` | `fps 30` (default 30) |
| `export MODE` | `export 1080p`; `auto` (default), `native`, `720p`, `1080p`, `1440p`, `2160p` |
| `lang CODE` | `lang en` (default language for narration) |
| `font PATH` | `font "assets/My Font.ttf"` (optional) |
| `music PATH [volume=GAIN]` | `music "assets/bed.wav" volume=0.15` (loops; linear gain) |
| `music-fx NAME [PARAM=VALUE ...]` | `music-fx fade-out duration=1s` |
| `captions MODE [OPTIONS]` | `captions both auto=true lang=eng size=22 margin=18`. Modes: `soft` (selectable MP4 track; default for explicit cues), `burn` (always visible), `both`, `off`. `captions auto` enables automatic narration cues in a soft track. `lang` labels the whole track with a three-letter code (`und` is the default). `size` and `margin` style burned captions. |
| `subtitle PATH.srt` | `subtitle "assets/subtitles.srt"` imports a UTF-8 SRT using absolute times in the final timeline. |

## Inside a scene

| Command | Example / behavior |
|---|---|
| `scene ["Title"] [TIME]` | `scene "Intro" 3s` starts a shot with a centered title. `scene` alone starts an untitled shot. |
| `duration TIME` | `duration 4s` is an alternative to specifying the duration on `scene`. |
| `bg COLOR` | `bg #182C50` (solid color); use one background command per scene. |
| `gradient FROM TO` | `gradient #10203A #493474` |
| `image PATH` | `image "assets/Moon surface.png"` |
| `video PATH [OPTIONS]` | `video "assets/orbit.mp4" in=2s out=8s speed=1.5 audio=true volume=0.3`. Audio defaults to off; speed is 0.25–4×. `in` and `out` are source times. If `out` is provided and there is no narration or explicit duration, the trimmed, retimed span sets the scene length. Short picture sources hold their last frame. |
| `text "Content" [OPTIONS]` | `text "NASA archive" size=26 x=0.05 y=0.85 color=#fff bold=true box=#182C50 start=1s end=3s`. Repeat for multiple titles. Positions are fractions from the top left; omitted axes center. `start`/`end` are scene-relative. |
| `overlay PATH [OPTIONS]` | `overlay "logo.png" x=0.1 y=0.1 width=0.3 opacity=0.85 start=500ms end=3s`. `width`, `opacity`, `x` and `y` are fractions. Add `x_to` and/or `y_to` with `end` for linear motion. |
| `overlay-video PATH [OPTIONS]` | Same positioning and motion controls as `overlay`, but uses a silent video. The overlay starts at `start` and disappears at its source end or the specified `end`. |
| `overlay-fx NAME [PARAM=VALUE ...]` | `overlay-fx "Ultra Key" color=#00ff00 similarity=0.15` applies to the preceding overlay. See [the native effects guide](EFFECTS.md), or `vidterminal effects` for supported overlays. |
| `sound PATH [OPTIONS]` | `sound "impact.wav" at=750ms in=100ms out=1s volume=0.5`. `at` is scene-relative; `in` and `out` trim the source. Multiple sounds can overlap. |
| `sound-fx NAME [PARAM=VALUE ...]` | `sound-fx bass gain=4` applies to the preceding `sound` clip. |
| `caption START END "Text"` | `caption 500ms 2s "[Engine rumbling]"`. Times are relative to the start of the scene. Repeat for more cues. Explicit cues override auto captions for that scene. |
| `chapter "Name"` | `chapter "Lunar orbit"` adds a navigable MP4 chapter at the scene start. |
| `say "Script" [OPTIONS]` | `say "Bonjour !" lang=fr voice=F2 pad_before=250ms`. Optional `lang`, `voice`, `speed`, `volume`, `pad_before`, `pad_after`. Supertonic uses exactly eight steps. |
| `effect NAME [PARAM=VALUE ...]` | `effect blur sigma=2` (applies to picture before titles) |
| `voice-fx NAME [PARAM=VALUE ...]` | `voice-fx highpass freq=250` (after `say`) |
| `transition NAME [TIME]` | `transition wipe-left 400ms` (out to the next scene; omit on the last scene) |

If duration is omitted, a scene fits its narration or lasts three seconds without speech. Transitions overlap adjacent scenes, reducing total runtime; the default is a hard cut. Use `vidterminal effects` for supported effects, parameter ranges, and transitions. The DSL accepts trusted local media paths, relative to the storyboard file (or the working directory for stdin and Python). It does not generate new footage from a text prompt; provide local footage or use generated backgrounds, titles, and narration.

## Commands an agent can run

```sh
vidterminal guide
vidterminal template --format film --narrated
vidterminal check movie.film
vidterminal inspect movie.film
vidterminal compile movie.film
vidterminal render movie.film -o movie.mp4 --json
```

To export the subtitle track as a separate file, use `vidterminal render movie.film -o movie.mp4 --srt movie.srt --json`. The sidecar is written even when MP4 captions are off (it is empty if there are no cues). Burned captions require FFmpeg built with the `subtitles` filter (libass); soft captions do not. Auto captions use the generated narration's duration for approximate phrase timing, not word alignment or transcription of existing audio. `both` keeps the burned captions on screen and adds a selectable duplicate track for players that support it.

`compile` emits the equivalent JSON storyboard, not an MP4. Use `-` in place of a file to read the DSL from stdin. `check` reports syntax, media paths, timeline settings and line numbers without running FFmpeg or Supertonic. A successful render writes an MP4 and emits its `output` path in JSON. A failed check or render exits nonzero; use the error to fix the `.film` and retry.
