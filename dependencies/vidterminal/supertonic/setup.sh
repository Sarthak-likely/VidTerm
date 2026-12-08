#!/usr/bin/env bash
# Installs the bundled Supertonic engine into a per-user virtualenv and model
# cache, so narration works from a fresh checkout without pip-cloning another
# repo. Safe to re-run; it is idempotent.
#
#   - The pure-Python `supertonic` package is vendored in ./supertonic and is
#     copied into the virtualenv's site-packages (no build step).
#   - The native/mediapip packages in requirements.txt are installed (needs
#     network access the first time).
#   - The TTS model (ONNX weights + voice styles) is stored compressed and
#     split into sub-100MB parts in ./model; this script reassembles and
#     extracts them into the model cache.
#
# Overrides: PYTHON=<python3>  SUPERTONIC_CACHE_DIR=<dir>
set -euo pipefail
cd "$(dirname "$0")"

PYTHON_BIN="${PYTHON:-python3}"
PIPX_VENV="$HOME/.local/share/pipx/venvs/supertonic"
VENV_PYTHON="$PIPX_VENV/bin/python"
MODEL_CACHE="${SUPERTONIC_CACHE_DIR:-$HOME/.cache/supertonic3}"

echo "[supertonic] interpreter : $PYTHON_BIN"
echo "[supertonic] venv       : $PIPX_VENV"
echo "[supertonic] model cache : $MODEL_CACHE"

if [ ! -x "$VENV_PYTHON" ]; then
    echo "[supertonic] creating virtualenv $PIPX_VENV"
    "$PYTHON_BIN" -m venv "$PIPX_VENV"
fi

deps_ready=1
"$VENV_PYTHON" - <<'PY' || deps_ready=0
import importlib
for name in ('numpy', 'onnxruntime', 'soundfile', 'huggingface_hub', 'sounddevice'):
    importlib.import_module(name)
PY

if [ "$deps_ready" = 1 ]; then
    echo "[supertonic] Python dependencies already installed"
else
    if ! "$VENV_PYTHON" -m pip --version >/dev/null 2>&1; then
        echo "[supertonic] bootstrapping pip in the virtualenv"
        "$VENV_PYTHON" -m ensurepip --upgrade >/dev/null 2>&1 || true
    fi
    if ! "$VENV_PYTHON" -m pip --version >/dev/null 2>&1; then
        echo "[supertonic] virtualenv has no pip; recreating $PIPX_VENV"
        rm -rf "$PIPX_VENV"
        "$PYTHON_BIN" -m venv "$PIPX_VENV"
    fi
    echo "[supertonic] installing Python dependencies (network required on first run)"
    "$VENV_PYTHON" -m pip install --quiet --upgrade pip
    "$VENV_PYTHON" -m pip install --quiet -r requirements.txt
fi

echo "[supertonic] installing vendored supertonic package source"
rm -rf "$PIPX_VENV/lib/"*/site-packages/supertonic
for sp in "$PIPX_VENV/lib/"*/site-packages; do
    cp -a supertonic "$sp/"
done

NEED_MODEL=
for f in \
    onnx/duration_predictor.onnx onnx/text_encoder.onnx \
    onnx/vector_estimator.onnx onnx/vocoder.onnx \
    onnx/tts.json onnx/unicode_indexer.json; do
    [ -f "$MODEL_CACHE/$f" ] || NEED_MODEL=1
done

if [ -n "${NEED_MODEL:-}" ]; then
    shopt -s nullglob
    archive=(model/*.part* model/*.tar.gz model/*.tgz)
    shopt -u nullglob
    if [ ${#archive[@]} -gt 0 ]; then
        echo "[supertonic] extracting bundled model into $MODEL_CACHE"
        mkdir -p "$MODEL_CACHE"
        cat "${archive[@]}" | tar -xzf - -C "$MODEL_CACHE"
    else
        echo "[supertonic] no model archive bundled; it will download on first use"
    fi
else
    echo "[supertonic] model already present; skipping extraction"
fi

echo "[supertonic] done. Narration is ready."
echo "   Wrapper: $PWD/supertonic_tts.py"
echo "   Direct CLI: $VENV_PYTHON $PWD/supertonic_tts.py --help"
echo "   Set SUPERTONIC_TTS=\"$PWD/supertonic_tts.py\" if not using the bundled Vidterminal engine."
