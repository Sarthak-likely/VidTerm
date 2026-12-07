# Bundled source

These are regular source files in VidTerm, not Git submodules. No separate checkouts are needed to build the editor or render a `.film` storyboard.

- [`ncursespp/`](ncursespp/) contains the single-header [ncurses++](https://github.com/Sarthak-likely/ncurses-plus-plus) library from `abf0ba3`, identical to the header previously at the VidTerm root.
- [`vidterminal/`](vidterminal/) contains the [Vidterminal](https://github.com/Sarthak-likely/Vidterminal) CLI and Python modules, the guide and effects reference, the built-in templates, and the optional Supertonic wrapper. This snapshot uses the local source from `21c4a87` plus the working-copy renderer updates (`vidterminal.py` blob `230b7d5`). The bundled wrapper is run through Python rather than a developer-specific shebang.

Upstream demos, examples, tests, standalone launcher/editor, Git metadata, and generated media are not included. Python and FFmpeg are installed separately; Supertonic and FilmCraft are optional.
