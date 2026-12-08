# Bundled Supertonic narration engine

Supertonic is the optional TTS engine Vidterminal uses for `say` / narration
lines. This folder bundles the wrapper and the engine source, and can install
them into a per-user virtualenv. The speech model is downloaded on first use,
or can be supplied as an offline archive.

| What | Where |
| --- | --- |
| `supertonic` pip package (v1.3.1, MIT) | `supertonic/` (vendored source) |
| Native/Python runtime deps | `requirements.txt` (`onnxruntime`, `numpy`, `soundfile`, `huggingface-hub`, `sounddevice`) |
| Setup script | `setup.sh` |
| Vidterminal wrapper | `supertonic_tts.py` |
| Optional offline model archive | `model/*.part*` (not included in the source tree) |

## Install

```sh
bash dependencies/vidterminal/supertonic/setup.sh
```

This:

1. Creates a virtualenv at `~/.local/share/pipx/venvs/supertonic` (the same
   path Vidterminal's renderer looks for by default).
2. Installs `requirements.txt` (needs network access the first time).
3. Copies the vendored `supertonic` package into that virtualenv.
4. Extracts `model/*.part*` into the model cache if an offline archive is
   present. Otherwise the model is downloaded from Hugging Face
   (`Supertone/supertonic-3`) on the first narration render.

The model cache defaults to `~/.cache/supertonic3` and is about 370 MB after
extraction. Set `SUPERTONIC_CACHE_DIR` to use a different location.

After running the installer, narration works via the bundled Vidterminal engine
with no extra environment variables. To point a different Vidterminal install
at this wrapper, set:

```sh
export SUPERTONIC_TTS="$PWD/dependencies/vidterminal/supertonic/supertonic_tts.py"
```

Set `SUPERTONIC_PYTHON` to choose a specific interpreter if the wrapper is run
outside the default virtualenv. The wrapper needs that virtualenv's packages, so
run it with the venv Python rather than relying on its shebang:

```sh
SUPERTONIC_PY=~/.local/share/pipx/venvs/supertonic/bin/python
"$SUPERTONIC_PY" dependencies/vidterminal/supertonic/supertonic_tts.py --list-voices
"$SUPERTONIC_PY" dependencies/vidterminal/supertonic/supertonic_tts.py --text "Hello" --output hello.wav
```

The bundled Vidterminal engine selects this venv automatically when it is
present, so narration inside VidTerm needs no extra environment variables.

## Offline model archive

To avoid the Hugging Face download, place the model archive split into parts
under `model/` before running `setup.sh`. The script reassembles the parts with
`cat model/*.part* | tar -xzf -`. A single archive is fine too; split it only if
a hosting service limits individual file sizes.

## Notes

- The `server/` subpackage inside `supertonic/` is unused by Vidterminal but is
  kept verbatim so the vendored package matches upstream exactly.
- `supertonic` is MIT (Supertone Inc.); see [LICENSE](LICENSE). The model
  weights are from the [Supertone/supertonic-3](https://huggingface.co/Supertone/supertonic-3)
  Hugging Face repo and are subject to their terms.
- Narration requires network access on first use unless the model is already
  cached or an offline archive is provided.
