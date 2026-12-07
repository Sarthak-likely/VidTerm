# VidTerm

VidTerm is a true-colour terminal storyboard editor for [Vidterminal](https://github.com/Sarthak-likely/Vidterminal). It provides a desktop-terminal workflow for authoring `.film` storyboards, checking them, and launching renders. The project also includes **ncursespp**, a single-header, zero-external-dependency C11 implementation of the ncurses-style terminal UI API used by the editor.

## Features

- UTF-8 editing with grouped undo/redo, mouse selection, soft wrapping, find/replace, and a command palette.
- Live storyboard validation, scene outline, media browser, templates, and guided help.
- Background renders with progress and logs, using the Vidterminal engine.
- Optional AI-agent panel for OpenAI-compatible endpoints. API-key overrides are stored locally in `~/.config/vidterm/ai.conf` with restrictive permissions.
- `ncursespp.h` provides terminal windows, input, colors, panels, menus, forms, Unicode support, and additional UI helpers without linking ncurses.

## Requirements

- A POSIX system with a C compiler (GCC or TCC) and `make`.
- `curl` for the optional AI-agent integration.
- [Vidterminal](https://github.com/Sarthak-likely/Vidterminal) for storyboard validation and video rendering. VidTerm can still be used as an editor without it.
- A terminal with UTF-8 support is recommended.

## Build and run

```sh
make
./vidterm [storyboard.film]
```

For example, open the included starter storyboard:

```sh
./vidterm storyboard.film
```

The Makefile also provides `make test`, `make asan`, and `make tcc`. `make clean` removes generated executables.

## Using the ncursespp header

Define `NCURSESPP_IMPLEMENTATION` in exactly one C translation unit before including the header:

```c
#define NCURSESPP_IMPLEMENTATION
#include "ncursespp.h"
```

Then compile with a C11-compatible compiler. The implementation uses POSIX terminal APIs and does not require linking libncurses.

## Storyboard examples

- `storyboard.film` is a small starter example.
- `ncursespp/ncursespp.film` and `ncursespp/ncursespp-long.film` are larger showcase storyboards. Their source media is under `ncursespp/assets/`.

## License

No license file is currently included. All rights reserved unless the project owner specifies otherwise.
