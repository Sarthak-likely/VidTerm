# VidTerm

VidTerm is a true-colour terminal editor for writing, checking, and rendering `.film` storyboards. The [Vidterminal](https://github.com/Sarthak-likely/Vidterminal) rendering engine and the [ncurses++](https://github.com/Sarthak-likely/ncurses-plus-plus) terminal UI library are bundled as source in [`dependencies/`](dependencies/). One checkout is enough.

## Features

- UTF-8 editing with grouped undo/redo, mouse selection, soft wrapping, find/replace, and a command palette.
- Live storyboard validation, scene outline, media browser, templates, and guided help.
- Background renders with progress and logs, using the bundled Vidterminal engine.
- Optional AI-agent panel for OpenAI-compatible endpoints. API-key overrides are stored locally in `~/.config/vidterm/ai.conf` with restrictive permissions.
- Terminal windows, input, colors, panels, menus, forms, and Unicode support without linking system ncurses.

## Requirements

- A POSIX system with a C compiler (GCC or TCC) and `make`. A UTF-8 terminal is recommended.
- Python 3.10+ for storyboard validation and other engine features.
- FFmpeg and FFprobe, with `libx264` for MP4 export. Titles and gradients also need FFmpeg's `drawtext` and `gradients` filters, respectively, and titles need a font.
- `curl` for the optional AI-agent integration.
- Supertonic for optional narration. The [wrapper](dependencies/vidterminal/supertonic/supertonic_tts.py) is bundled, but its Python packages and speech model are not. Set `SUPERTONIC_PYTHON` if you install them in a separate Python environment.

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
