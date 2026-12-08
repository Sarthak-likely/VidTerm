# VidTerm

VidTerm is a true-colour terminal editor for writing, checking, and rendering `.film` storyboards. The [Vidterminal](https://github.com/Sarthak-likely/Vidterminal) rendering engine and the [ncurses++](https://github.com/Sarthak-likely/ncurses-plus-plus) terminal UI library are bundled as source in [`dependencies/`](dependencies/). One checkout is enough.

## Features

- UTF-8 editing with grouped undo/redo, mouse selection, soft wrapping, find/replace, and a command palette.
- Live storyboard validation, scene outline, media browser, templates, and guided help.
- Background renders with progress and logs, using the bundled Vidterminal engine.
- Optional AI-agent panel for OpenAI-compatible endpoints. It reads providers and models from OpenCode's `opencode.json`, supports multiple custom providers, and can auto-detect a provider's models from its `/models` endpoint. API keys and other overrides are stored locally in `~/.config/vidterm/ai.conf` with restrictive permissions.
- Web research in the agent: `search_web` and `fetch_url` tools let the model look up current topics before writing a storyboard. A free Wikipedia search works out of the box; configure a search API (Brave, Serper, Tavily, Bing, Exa, Parallel, Firecrawl, TinyFish, GitHub) under AI → Web search & fetch… for fresher coverage.
- GitHub search in the agent: choose GitHub under AI → Web search & fetch… to search repositories through the GitHub REST API. It works without a key against `api.github.com`; add a personal access token for higher rate limits. Queries prefixed with `code:`, `issues:` or `users:` use GitHub's code, issue/pull-request and user search endpoints instead.
- Terminal windows, input, colors, panels, menus, forms, and Unicode support without linking system ncurses.

## Requirements

- A POSIX system with a C compiler (GCC, Clang, or TCC) and `make` to build from source. A UTF-8 terminal is recommended.
- Python 3.10+ for storyboard validation and other engine features.
- FFmpeg and FFprobe, with `libx264` for MP4 export. Titles and gradients also need FFmpeg's `drawtext` and `gradients` filters, respectively, and titles need a font.
- `curl` for the optional AI-agent integration.
- Supertonic for optional narration. The [wrapper](dependencies/vidterminal/supertonic/supertonic_tts.py), vendored Python package and installer are bundled; the runtime dependencies and speech model are installed on demand. See [Optional: narration with Supertonic](#optional-narration-with-supertonic).

For example, on Arch Linux, install the build and render tools with:

```sh
sudo pacman -S --needed base-devel python ffmpeg fontconfig noto-fonts
```

## Build and run

Open the included starter storyboard from the repository root:

```sh
make
./vidterm storyboard.film
```

VidTerm finds `dependencies/vidterminal/vidterminal.py` relative to the executable, so you can open storyboards from other directories. Keep `dependencies/` alongside the built `vidterm`. To use a different engine, set its path in F12 Settings or set `VIDTERMINAL=/path/to/vidterminal.py`.

The Makefile also provides `make test`, `make asan`, and `make tcc`. `make clean` removes generated executables.

To use the bundled renderer without opening the editor:

```sh
python3 dependencies/vidterminal/vidterminal.py doctor
python3 dependencies/vidterminal/vidterminal.py check storyboard.film
python3 dependencies/vidterminal/vidterminal.py render storyboard.film -o outputs/hello.mp4 --json
```

## Install globally

The install script builds VidTerm and keeps the executable next to its bundled engine, so the editor works from any directory:

```sh
./install.sh              # /usr/local, uses sudo when needed
./install.sh --user       # ~/.local, no sudo
./install.sh --prefix /opt/vidterm
```

It installs:

```text
/usr/local/bin/vidterm                       symlink
/usr/local/lib/vidterm/vidterm               executable
/usr/local/lib/vidterm/dependencies/...      bundled Vidterminal engine
/usr/local/share/doc/vidterm/                README and sample storyboard
```

The symlink is resolved to the real binary, which finds its engine through `dependencies/` beside it. Do not move the executable away from that directory. `make install` does the same thing, and `./install.sh --uninstall` (or `make uninstall`) removes the installed files while keeping your settings in `~/.config/vidterm`.

After installing, audit the result:

```sh
vidterm --doctor
```

The audit resolves the engine the same way the editor does and runs the engine's own doctor. It reports the executable and engine paths, Python, FFmpeg/FFprobe, curl, the config directory, and FFmpeg filters/encoders. The engine line ends with `(bundled)` for a complete install; `PATH fallback`, `VIDTERMINAL`, `config override` or `MISSING` mean the editor is using a different engine or none at all.

`make install` and `make uninstall` wrap the same script; set `PREFIX=` to change the location, or `DESTDIR=` to stage an install for packaging without running the editor audit.

### What works after a global install

| Feature | Needs |
| --- | --- |
| Editing, highlighting, navigation, help | nothing beyond the install |
| Checking and rendering `.film` → MP4 | Python 3.10+ and FFmpeg/FFprobe with `libx264` |
| Titles and gradients | FFmpeg `drawtext` and `gradients`, plus a font |
| AI agent, web search, fetch URL | `curl` and a configured model/search provider |
| Narration (`say "..."`) | optional Supertonic setup, see below |
| In-editor WAV preview and UI sounds | Linux ALSA; unavailable on macOS |

If the audit reports the engine as `MISSING`, the executable was moved away from `PREFIX/lib/vidterm/dependencies`; reinstall or set `VIDTERMINAL=/path/to/vidterminal.py`. The installer does not install the speech model; `./install.sh --with-narration` runs the Supertonic setup and downloads it on first use.

## Optional: narration with Supertonic

Narration lines (`say "..."` in a `.film` storyboard) use the [Supertonic](https://github.com/Supertone-Inc/supertonic) TTS engine. This is optional; editing, checking and silent renders work without it. The wrapper, vendored Python package and setup script are included in this checkout.

Run the installer once:

```sh
bash dependencies/vidterminal/supertonic/setup.sh
```

It creates a virtualenv at `~/.local/share/pipx/venvs/supertonic` (the path Vidterminal already looks for), installs the packages in [`requirements.txt`](dependencies/vidterminal/supertonic/requirements.txt), and copies the vendored `supertonic` package into it. The model is then downloaded from Hugging Face on the first narration render and cached in `~/.cache/supertonic3` (about 370 MB).

For an offline install, put the model archive parts (`model/*.part*`) in [`dependencies/vidterminal/supertonic/model/`](dependencies/vidterminal/supertonic/model/) before running the script; it reassembles and extracts them instead of downloading. Extra environment variables:

- `SUPERTONIC_CACHE_DIR` — change the model cache location.
- `SUPERTONIC_TTS` — use a different `supertonic_tts.py` wrapper.
- `SUPERTONIC_PYTHON` — use a specific Python interpreter for the wrapper.

See [`dependencies/vidterminal/supertonic/README.md`](dependencies/vidterminal/supertonic/README.md) for details. In-editor WAV preview and sound effects use ALSA on Linux and are unavailable on macOS; rendered narration works on both.

## Test on Linux (x86_64)

The `VidTerm-linux-x86_64.zip` release bundle contains the Linux executable, editor and dependency sources, and the example storyboards and media. Extract it and run:

```sh
unzip VidTerm-linux-x86_64.zip
cd VidTerm-linux-x86_64
./vidterm --version
./vidterm storyboard.film
```

The editor opens without additional tools. To check and render storyboards, install Python 3.10+ and FFmpeg with `libx264`, then run:

```sh
python3 dependencies/vidterminal/vidterminal.py doctor
./vidterm storyboard.film
```

On Arch Linux, for example:

```sh
sudo pacman -S --needed python ffmpeg fontconfig noto-fonts
```

Narration is optional and needs the Supertonic setup described above.

## Test on macOS (Apple Silicon)

The `VidTerm-macos-arm64.zip` test bundle contains the terminal executable, the editor and bundled dependency sources, and the example storyboards and media. The binary targets macOS 26.0 or newer, including Tahoe 26.2. Extract the whole ZIP and run these commands in Terminal from the extracted `VidTerm-macos-arm64` folder:

```sh
./vidterm --version
./vidterm storyboard.film
```

The editor can open without additional tools. To check storyboards and render the starter MP4, install Python and the full FFmpeg build with [Homebrew](https://brew.sh/):

```sh
brew install python ffmpeg-full
export PATH="$(brew --prefix ffmpeg-full)/bin:$PATH"
python3 dependencies/vidterminal/vidterminal.py doctor
./vidterm storyboard.film
```

`ffmpeg-full` is not added to `PATH` by default, so run the `export` in each new Terminal session before launching VidTerm. In the editor, press **F2** to check, **F5** to render, and **Ctrl+Q** to quit. On a Mac keyboard you may need to hold **Fn** for the function keys.

The test executable is ad-hoc signed, not notarized. If macOS blocks it, you can build locally from the included source. Install the Command Line Tools with `xcode-select --install` if needed, then run:

```sh
MACOSX_DEPLOYMENT_TARGET=26.0 make -B CC=clang
make test CC=clang
./vidterm storyboard.film
```

To cross-compile the same target from Linux with Zig, run `make macos-arm64`. The output is `outputs/macos-arm64/vidterm`; keep `dependencies/` beside it when moving it into a test bundle.

The in-editor WAV preview and sound effects rely on Linux ALSA and are unavailable on macOS. This does not affect audio in rendered videos. Narration is optional and requires a separate Supertonic installation; the test bundle does not include the speech model.

## Using the ncursespp header

Define `NCURSESPP_IMPLEMENTATION` in exactly one C translation unit before including the [bundled header](dependencies/ncursespp/ncursespp.h):

```c
#define NCURSESPP_IMPLEMENTATION
#include "dependencies/ncursespp/ncursespp.h"
```

Then compile with a C11-compatible compiler. The implementation uses POSIX terminal APIs and does not require linking libncurses.

## Storyboard examples

- `storyboard.film` is a small starter example.
- `ncursespp/ncursespp.film` and `ncursespp/ncursespp-long.film` are larger showcase storyboards. Their source media is under `ncursespp/assets/`.

## License

No license file is currently included. All rights reserved unless the project owner specifies otherwise.
