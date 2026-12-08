#!/usr/bin/env python3
"""Supertonic TTS + sounddevice playback CLI.

A small wrapper that synthesizes speech with the `supertonic` package
(installed via pipx) and plays it back with `sounddevice`. Text can be
provided from a file, as a command-line argument, or typed/pipe via stdin.

Examples
--------
# Interactively type text, play it, and save a WAV:
    supertonic_tts.py --output out.wav

# Read text from a file and play it:
    supertonic_tts.py --input-file speech.txt

# Pipe text in, save WAV, skip playback:
    echo "Hello from Supertonic" | supertonic_tts.py --output hi.wav --no-play

# Faster generation (fewer denoising steps), female voice:
    supertonic_tts.py --fast --voice F1 --text "Quick synthesis"

# Select a voice / language / quality:
    supertonic_tts.py --text "Bonjour le monde" --lang fr --voice F1 --quality

# List available voice styles and languages (fast, no model load):
    supertonic_tts.py --list-voices
"""

from __future__ import annotations

import argparse
import locale
import os
import sys
import time
from pathlib import Path


def _ensure_utf8_locale() -> None:
    """Make the process use a UTF-8 locale for the C library/readline.

    readline decodes terminal input using the active locale's encoding. If
    that locale is not UTF-8 (e.g. ``POSIX``/``C``), pasted non-ASCII text
    such as Devanagari (Hindi) gets mangled. We adopt a UTF-8 locale before
    readline initializes so Unicode paste works regardless of the shell.
    """
    try:
        current = locale.setlocale(locale.LC_CTYPE, None) or ""
        if "utf" in current.lower().replace("-", ""):
            return  # already a UTF-8 locale
    except locale.Error:
        pass
    for name in ("C.UTF-8", "en_US.UTF-8", "en_US.utf8"):
        try:
            locale.setlocale(locale.LC_CTYPE, name)
            return
        except locale.Error:
            continue


_ensure_utf8_locale()

# readline enables arrow-key history, but it can interfere with pasting in
# some terminals. Set SUPERTONIC_NO_READLINE=1 to disable history and fall
# back to the plain (readline-free) input which always handles Unicode paste.
if os.environ.get("SUPERTONIC_NO_READLINE", "") == "1":
    READLINE_OK = False
else:
    try:
        import readline
        READLINE_OK = True
    except ImportError:  # no readline (rare) -> just no history
        READLINE_OK = False

# Persistent history location (used by the interactive session).
HISTORY_FILE = Path.home() / ".supertonic_history"
HISTORY_MAX = 500

import numpy as np
import sounddevice as sd

from supertonic import TTS, AVAILABLE_LANGUAGES
from supertonic.loader import get_cache_dir, list_available_voice_style_names

DEFAULT_VOICE = "M1"

# Default denoising steps (balance of quality/speed).
DEFAULT_STEPS = 6
FAST_STEPS = 4
QUALITY_STEPS = 12


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="supertonic_tts",
        description="Generate TTS with Supertonic and play it back via sounddevice.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
        epilog=(
            "Voices: M1-M5 (male) and F1-F5 (female) — run "
            "'supertonic_tts.py --list-voices' for the full list.\n"
            "Speed presets: --fast (4 steps) < default (6) < --quality (12); "
            "use --steps to override any preset.\n"
            "No arguments on a terminal: loads the model into an interactive "
            "session where you can adjust parameters live.\n"
            "Examples:\n"
            "  supertonic_tts.py -t 'Hello world' -o hi.wav --voice F2\n"
            "  supertonic_tts.py --input-file speech.txt --fast\n"
            "  echo 'Hi' | supertonic_tts.py --stdin --no-play -o out.wav\n"
        ),
    )

    # --- Input sources (mutually exclusive: file / argument / stdin) ---
    source = parser.add_mutually_exclusive_group()
    source.add_argument(
        "--input-file", "-f", type=Path,
        help="Read text to synthesize from this file.",
    )
    source.add_argument(
        "--text", "-t", type=str,
        help="Text to synthesize (given directly on the command line).",
    )
    source.add_argument(
        "--stdin",
        action="store_true",
        help="Read text from stdin (default when the other input options are omitted).",
    )

    # --- Voice ---
    parser.add_argument(
        "--voice", "-v", default=DEFAULT_VOICE,
        help="Voice style name (M1-M5 male, F1-F5 female).",
    )
    parser.add_argument(
        "--lang", "-l", default="en",
        help="Language code, or 'na' for language-agnostic fallback.",
    )
    parser.add_argument(
        "--list-voices", action="store_true",
        help="List available voice styles and languages (fast), then exit.",
    )

    # --- Synthesis speed / quality presets ---
    speed = parser.add_mutually_exclusive_group()
    speed.add_argument(
        "--fast", action="store_true",
        help=f"Faster generation using {FAST_STEPS} denoising steps.",
    )
    speed.add_argument(
        "--quality", action="store_true",
        help=f"Higher quality using {QUALITY_STEPS} denoising steps (slower).",
    )
    parser.add_argument(
        "--steps", type=int, default=None,
        help=f"Explicit number of denoising steps (overrides --fast/--quality; default {DEFAULT_STEPS}).",
    )
    parser.add_argument(
        "--speed", type=float, default=1.05,
        help="Speech speed multiplier (0.7-2.0).",
    )
    parser.add_argument(
        "--threads", type=int, default=None,
        help="ONNX intra-op threads (default: auto).",
    )

    # --- Output / playback ---
    parser.add_argument(
        "--output", "-o", type=Path,
        help="Save the synthesized audio as a WAV file at this path.",
    )
    parser.add_argument(
        "--no-play", action="store_true",
        help="Do not play audio through sounddevice.",
    )
    parser.add_argument(
        "--playback-device", type=int, default=None,
        help="sounddevice output device index (see 'python -m sounddevice').",
    )

    return parser


def cli() -> argparse.Namespace:
    return build_parser().parse_args()


def resolve_steps(args: argparse.Namespace) -> int:
    """Resolve denoising steps from --steps / --fast / --quality / default."""
    if args.steps is not None:
        if args.steps < 1:
            raise SystemExit("error: --steps must be >= 1")
        return args.steps
    if args.fast:
        return FAST_STEPS
    if args.quality:
        return QUALITY_STEPS
    return DEFAULT_STEPS


def read_text(args: argparse.Namespace) -> str:
    """Return the input text from file / --text / stdin."""
    if args.input_file is not None:
        if not args.input_file.is_file():
            raise SystemExit(f"error: input file not found: {args.input_file}")
        return args.input_file.read_text(encoding="utf-8").strip()

    if args.text is not None:
        return args.text.strip()

    # stdin (piped or interactive)
    if not sys.stdin.isatty():
        return sys.stdin.read().strip()
    print("Enter text to synthesize (Ctrl-D / Ctrl-Z to finish):", file=sys.stderr)
    return sys.stdin.read().strip()


def list_voices() -> tuple[list[str], list[str]]:
    """Return (voice_names, languages). Avoids loading the full ONNX model."""
    try:
        voices = list_available_voice_style_names(get_cache_dir())
    except Exception:
        # Model not downloaded yet -> fall back to loading the full model.
        tts = TTS()
        voices = tts.voice_style_names
    return voices, list(AVAILABLE_LANGUAGES)


def validate_voice(args: argparse.Namespace, voices: list[str]) -> None:
    if args.voice not in voices:
        raise SystemExit(
            f"error: unknown voice '{args.voice}'. "
            f"Available voices: {', '.join(voices)}"
        )


def synthesize(tts: TTS, text: str, args: argparse.Namespace) -> tuple[np.ndarray, np.ndarray]:
    style = tts.get_voice_style(args.voice)
    steps = resolve_steps(args)
    print(
        f"Synthesizing {len(text)} chars | voice '{args.voice}' | lang "
        f"'{args.lang}' | {steps} steps ..."
    )
    t0 = time.perf_counter()
    wav, duration = tts.synthesize(
        text,
        voice_style=style,
        total_steps=steps,
        speed=args.speed,
        lang=args.lang,
    )
    dt = time.perf_counter() - t0
    print(f"  synthesis took {dt:.2f}s (audio {float(duration[0]):.2f}s)")
    return wav, duration


def play(wav: np.ndarray, samplerate: int, device: int | None) -> None:
    sd.default.device = device  # if None, uses system default
    # Stop/discard any previous or still-pending playback first so clips
    # never queue up on top of each other — only the latest one plays.
    sd.stop()
    sd.play(wav.flatten(), samplerate=samplerate)
    sd.wait()


def interactive() -> None:
    """Load the model once and let the user synthesize text, adjusting
    parameters (voice, language, steps, speed, output) live via commands."""
    print("Supertonic TTS — interactive mode")
    try:
        _loc = locale.setlocale(locale.LC_CTYPE, None) or "?"
    except Exception:
        _loc = "?"
    print(
        f"[env] LC_CTYPE={_loc} | readline={'on' if READLINE_OK else 'off'} "
        f"(set SUPERTONIC_NO_READLINE=1 to disable history)"
    )
    print("Type text and press Enter to synthesize with current settings.")
    print("For multi-line text, wrap it in \"\"\" ... \"\"\".")
    print("Adjust settings with slash-commands; type /help to list them.")
    print()

    tts = TTS()  # load model once; parameters adjustable below
    voices, languages = list_voices()

    # Current settings (adjustable at runtime).
    S = {
        "voice": DEFAULT_VOICE,
        "lang": "en",
        "steps": DEFAULT_STEPS,
        "speed": 1.05,
        "output": None,   # Path or None
        "play": True,
    }

    def status() -> str:
        return (
            f"[voice={S['voice']} | lang={S['lang']} | steps={S['steps']} | "
            f"speed={S['speed']} | output={S['output'] or 'none'} | "
            f"play={'on' if S['play'] else 'off'}]"
        )

    def header() -> str:
        return f"tts> (settings) {status()}"

    def synth_text(text: str) -> None:
        args = argparse.Namespace(
            voice=S["voice"], lang=S["lang"], steps=S["steps"],
            speed=S["speed"], output=S["output"], play=S["play"],
        )
        try:
            validate_voice(args, voices)
            wav, duration = synthesize(tts, text, args)
            if S["output"] is not None:
                tts.save_audio(wav, str(S["output"]))
                print(f"  Saved WAV -> {S['output']}")
            if S["play"]:
                play(wav, tts.sample_rate, None)
        except Exception as e:  # keep the session alive on errors
            print(f"  error: {e}")

    def set_play(val: str) -> None:
        low = val.lower()
        if low in ("on", "1", "yes", "true"):
            S["play"] = True
        elif low in ("off", "0", "no", "false"):
            S["play"] = False
        else:
            print("  /play expects on or off")
            return
        print(f"  playback {'on' if S['play'] else 'off'}")

    class _QuitInteractive(Exception):
        """Internal signal to leave the interactive session."""

    def try_read_multiline(line: str) -> str | None:
        """If `line` opens a triple-quoted block, read until the closing
        delimiter and return the inner text; otherwise return None.

        Robust to accidental extra quotes on the opening line, handles an
        unclosed block (returns what we have at EOF), and provides a
        /cancel escape hatch so a forgotten closing delimiter never hangs
        the session.
        """
        stripped = line.strip()
        delim_char = '"' if stripped.startswith('"""') else "'"
        if not stripped.startswith(delim_char * 3):
            return None
        delim3 = delim_char * 3
        # Strip ALL leading delimiter characters (handles """" etc.) then spaces.
        content = stripped.lstrip(delim_char).lstrip()
        # Closing delimiter on the same line -> single-line block.
        if delim3 in content:
            return content.split(delim3, 1)[0].strip() or None
        buf = [content]
        while True:
            try:
                nxt = input("  ...> ")
            except EOFError:  # unterminated but still synthesize what we have
                return "\n".join(buf).strip() or None
            cmd = nxt.strip().lower()
            if cmd == "/cancel":
                print(f"  multi-line block cancelled (unclosed {delim3}).")
                return None
            if cmd in ("/quit", "/exit", "/q"):
                # User wants to leave entirely: signal the main loop.
                raise _QuitInteractive
            if delim3 in nxt:
                buf.append(nxt.split(delim3, 1)[0])
                break
            buf.append(nxt)
        return "\n".join(buf).strip() or None

    while True:
        try:
            line = input(header() + " ")
        except EOFError:  # Ctrl-D
            print()
            break
        line = line.strip()
        if not line:
            continue

        if line.startswith("/"):
            parts = line.split(None, 1)
            cmd, arg = parts[0].lower(), (parts[1].strip() if len(parts) > 1 else "")
            if cmd in ("/q", "/quit", "/exit", "/bye"):
                print("Bye.")
                break
            if cmd == "/help":
                print(
                    "Multi-line text: start with \"\"\" and end with \"\"\" "
                    "(content can span many lines; type /cancel inside to "
                    "abandon an unclosed block).\n"
                    "Commands:\n"
                    "  /voice NAME        set voice (M1-M5, F1-F5)\n"
                    "  /lang CODE         set language (or 'na' for auto)\n"
                    "  /steps N           set denoising steps (1+)\n"
                    "  /speed X           set speed (0.7-2.0)\n"
                    "  /output [PATH]     set WAV output path (empty clears)\n"
                    "  /play on|off       toggle playback\n"
                    "  /status            show current settings\n"
                    "  /list-voices       list voices and languages\n"
                    "  /quit              exit"
                )
            elif cmd == "/voice":
                if not arg:
                    print("  /voice requires a name"); continue
                if arg not in voices:
                    print(f"  unknown voice '{arg}'. Available: {', '.join(voices)}")
                else:
                    S["voice"] = arg; print(f"  voice -> {arg}")
            elif cmd == "/lang":
                if not arg:
                    print("  /lang requires a code"); continue
                if arg not in languages:
                    print(f"  unknown language '{arg}'. Available: {', '.join(languages)}")
                else:
                    S["lang"] = arg; print(f"  lang -> {arg}")
            elif cmd == "/steps":
                try:
                    n = int(arg)
                except ValueError:
                    print("  /steps requires an integer"); continue
                if n < 1:
                    print("  /steps must be >= 1"); continue
                S["steps"] = n; print(f"  steps -> {n}")
            elif cmd == "/speed":
                try:
                    x = float(arg)
                except ValueError:
                    print("  /speed requires a number"); continue
                if not 0.7 <= x <= 2.0:
                    print("  /speed must be between 0.7 and 2.0"); continue
                S["speed"] = x; print(f"  speed -> {x}")
            elif cmd == "/output":
                S["output"] = Path(arg) if arg else None
                print(f"  output -> {S['output'] or 'none'}")
            elif cmd == "/play":
                set_play(arg)
            elif cmd == "/status":
                print(f"  {status()}")
            elif cmd == "/list-voices":
                print("  Voices:", ", ".join(voices))
                print("  Languages:", ", ".join(languages))
            else:
                print(f"  unknown command '{cmd}' (try /help)")
            continue

        # Triple-quoted text -> multi-line input.
        try:
            multiline = try_read_multiline(line)
        except _QuitInteractive:
            print("Bye.")
            break
        if multiline is not None:
            synth_text(multiline)
            continue

        # Plain text -> synthesize with current settings.
        synth_text(line)


def setup_history() -> None:
    """Load persistent readline history (if available)."""
    if not READLINE_OK:
        return
    try:
        readline.set_history_length(HISTORY_MAX)
        if HISTORY_FILE.exists():
            readline.read_history_file(str(HISTORY_FILE))
    except Exception:
        pass


def save_history() -> None:
    """Persist readline history from this session."""
    if not READLINE_OK:
        return
    try:
        readline.write_history_file(str(HISTORY_FILE))
    except Exception:
        pass


def ensure_utf8() -> None:
    """Force UTF-8 for std streams so Unicode text (e.g. Devanagari) is
    not garbled into replacement characters when the terminal locale is
    not UTF-8 (e.g. POSIX/C)."""
    for stream in (sys.stdin, sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")
        except Exception:
            pass


def main() -> None:
    ensure_utf8()
    if len(sys.argv) == 1 and sys.stdin.isatty():
        # No arguments on a terminal -> load the model and go interactive.
        setup_history()
        interactive()
        save_history()
        return

    args = cli()

    voices, languages = list_voices()
    if args.list_voices:
        print("Available voice styles:", ", ".join(voices))
        print("Available languages:", ", ".join(languages))
        return

    if args.lang not in languages:
        raise SystemExit(
            f"error: unknown language '{args.lang}'. "
            f"Use --list-voices to see choices."
        )
    validate_voice(args, voices)

    text = read_text(args)
    if not text:
        raise SystemExit("error: no text provided.")

    tts = TTS(intra_op_num_threads=args.threads)

    wav, duration = synthesize(tts, text, args)

    if args.output is not None:
        tts.save_audio(wav, str(args.output))
        print(f"Saved WAV -> {args.output}")

    if not args.no_play:
        play(wav, tts.sample_rate, args.playback_device)
    else:
        pass  # intentionally silent

    print(f"Done. Generated {float(duration[0]):.2f}s of audio.")


if __name__ == "__main__":
    main()
