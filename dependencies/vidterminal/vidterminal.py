#!/usr/bin/env python3
"""Render a .film script or JSON storyboard to an MP4 with FFmpeg and Supertonic."""
from __future__ import annotations

import argparse
import concurrent.futures
import json
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

from vidterminal_core.film_dsl import parse_film
from vidterminal_core import filmcraft_backend
from vidterminal_core.subtitle_tracks import make_srt, read_srt, speech_cues
from vidterminal_core import editor_effects as fx
ENCODE = ['-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-preset', 'veryfast', '-crf', '20']
# Transition source frames are re-encoded once more, so keep them lossless.
LOSSLESS = ['-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-preset', 'ultrafast', '-qp', '0']
TTS_STEPS = 8
EXPORT_SIZES = {'720p': (1280, 720), '1080p': (1920, 1080), '1440p': (2560, 1440), '2160p': (3840, 2160)}
EXPORT_MODES = ('auto', 'native', *EXPORT_SIZES)

VIDEO_EFFECTS = {
    'fade-in': ({'duration': (.5, .001, 60)}, 'fade=t=in:st=0:d={duration}'),
    'fade-out': ({'duration': (.5, .001, 60)}, 'fade=t=out:st={start}:d={duration}'),
    'kenburns': ({'zoom': (1.3, 1, 4)}, ''),
    'grayscale': ({}, 'hue=s=0'),
    'sepia': ({}, 'colorchannelmixer=.393:.769:.189:0:.349:.686:.168:0:.272:.534:.131:0'),
    'negative': ({}, 'negate'),
    'flip-h': ({}, 'hflip'),
    'flip-v': ({}, 'vflip'),
    'vignette': ({'angle': (math.pi / 4, 0, math.pi / 2)}, 'vignette=angle={angle}'),
    'blur': ({'sigma': (3, 0, 30)}, 'gblur=sigma={sigma}'),
    'sharpen': ({'strength': (.8, 0, 5)}, 'unsharp=5:5:{strength}:5:5:0'),
    'hue': ({'degrees': (30, -360, 360)}, 'hue=h={degrees}'),
    'warm': ({}, 'colorbalance=rs=0.12:gs=0.02:bs=-0.10'),
    'cool': ({}, 'colorbalance=rs=-0.10:gs=0.02:bs=0.12'),
    'brighten': ({'amount': (.08, 0, 1)}, 'eq=brightness={amount}'),
    'darken': ({'amount': (.08, 0, 1)}, 'eq=brightness=-{amount}'),
    'grade': ({'brightness': (0, -1, 1), 'contrast': (1, 0, 3), 'saturation': (1, 0, 3), 'gamma': (1, .1, 4)},
              'eq=brightness={brightness}:contrast={contrast}:saturation={saturation}:gamma={gamma}'),
    'exposure': ({'stops': (0, -3, 3), 'black': (0, -.5, .5)}, 'exposure=exposure={stops}:black={black}'),
    'temperature': ({'kelvin': (6500, 1000, 40000), 'mix': (1, 0, 1)}, 'colortemperature=temperature={kelvin}:mix={mix}'),
    'pixelate': ({'size': (12, 1, 64)}, 'pixelize=w={size:.0f}:h={size:.0f}'),
    'chroma-shift': ({'red': (4, -64, 64), 'blue': (-4, -64, 64)}, 'chromashift=crh={red:.0f}:cbh={blue:.0f}'),
    'rotate': ({'degrees': (5, -360, 360)}, 'rotate={degrees}*PI/180:fillcolor=black'),
}
AUDIO_EFFECTS = {
    'volume': ({'volume': (.8, 0, 4)}, 'volume={volume}'),
    'fade-in': ({'duration': (.5, .001, 60)}, 'afade=t=in:d={duration}'),
    'fade-out': ({'duration': (.5, .001, 60), 'start': (None, 0, 3600)}, 'afade=t=out:st={start}:d={duration}'),
    'echo': ({'delay': (60, 1, 1000)}, 'aecho=0.8:0.88:{delay}:0.4'),
    'chorus': ({}, 'chorus=0.6:0.9:50|60:0.4|0.32:0.25|0.3:2|1.3:2|1.3'),
    'flanger': ({}, 'flanger=0:2:0.71:0.5:0.25:0.5'),
    'lowpass': ({'freq': (1200, 20, 20000)}, 'lowpass=f={freq}'),
    'highpass': ({'freq': (250, 20, 20000)}, 'highpass=f={freq}'),
    'equalizer': ({'freq': (1000, 20, 20000), 'gain': (3, -30, 30)}, 'equalizer=f={freq}:t=q:w=1:g={gain}'),
    'compressor': ({}, 'acompressor=threshold=0.125:ratio=2.5:attack=20:release=250'),
    'reverse': ({}, 'areverse'),
    'tempo': ({'tempo': (1.1, .5, 2)}, 'atempo={tempo}'),
    'gain': ({'db': (0, -60, 20)}, 'volume={db}dB'),
    'bass': ({'freq': (100, 20, 1000), 'gain': (3, -30, 30)}, 'bass=f={freq}:g={gain}'),
    'treble': ({'freq': (3000, 1000, 20000), 'gain': (3, -30, 30)}, 'treble=f={freq}:g={gain}'),
    'denoise': ({'amount': (12, .01, 50)}, 'afftdn=nr={amount}'),
}
VIDEO_EFFECTS.update(fx.FILMCRAFT_VIDEO)
AUDIO_EFFECTS.update(fx.FILMCRAFT_AUDIO)
OVERLAY_EFFECTS = {name: VIDEO_EFFECTS[name] for name in fx.OVERLAY_SAFE} | fx.KEYING
TRANSITIONS = {
    'cut': None, 'fade': 'fade', 'dissolve': 'dissolve', 'fade-black': 'fadeblack',
    'fade-white': 'fadewhite', 'radial': 'radial', 'zoom-in': 'zoomin', 'pixelize': 'pixelize',
    'horizontal-blur': 'hblur', 'diagonal': 'diagtl',
    **{f'{kind}-{side}': kind + side for kind in ('wipe', 'slide')
       for side in ('left', 'right', 'up', 'down')},
    **{name: name for name in ('circleopen', 'circleclose', 'smoothleft', 'smoothright')},
}


def fail(where, message):
    raise ValueError(f'{where}: {message}')


def obj(value, where, fields):
    if not isinstance(value, dict):
        fail(where, 'expected an object')
    for key in value:
        if key not in fields.split():
            fail(f'{where}.{key}', 'unknown field')
    return value


def array(value, where, limit=32):
    if not isinstance(value, list) or len(value) > limit:
        fail(where, f'expected a list of up to {limit} items')
    return value


def number(value, where, lo, hi, integer=False):
    if (type(value) not in ((int,) if integer else (int, float)) or not lo <= value <= hi):
        fail(where, f'expected {"an integer" if integer else "a number"} between {lo} and {hi}')
    return value


def string(value, where, limit=8192):
    if not isinstance(value, str) or not value.strip() or len(value) > limit or '\0' in value:
        fail(where, f'expected nonempty text of up to {limit} characters')
    return value


def choice(value, where, options):
    if not isinstance(value, str) or value not in options:
        fail(where, 'expected one of ' + ', '.join(options))
    return value


def color(value, where):
    if not isinstance(value, str) or not (m := re.fullmatch(r'(?:#|0x)?([a-fA-F0-9]{3}|[a-fA-F0-9]{6})', value)):
        fail(where, 'expected a hex color such as #223344')
    digits = m[1]
    return '0x' + (''.join(ch * 2 for ch in digits) if len(digits) == 3 else digits)


def local_file(value, where, base):
    path = (base / string(value, where, 4096)).resolve()
    if not path.is_file():
        fail(where, f'file not found: {path}')
    return path


def effect_param(value, where, rule, base):
    if isinstance(rule, fx.TextParam):
        if rule.kind == 'color':
            return color(value, where)
        if rule.kind == 'choice':
            return choice(value, where, rule.choices)
        if rule.kind == 'curve':
            if value == '':
                return ''
            points = string(value, where, 512).split()
            if not 2 <= len(points) <= 16:
                fail(where, 'expected 2–16 x/y points, e.g. "0/0 0.5/0.65 1/1"')
            parsed = []
            last = -1
            for pair in points:
                try:
                    x, y = [float(v) for v in pair.split('/')]
                except ValueError:
                    fail(where, f'invalid x/y point {pair!r}')
                if not (0 <= x <= 1 and 0 <= y <= 1 and x > last):
                    fail(where, 'points must be in 0–1 with strictly increasing x')
                xf, yf = f'{x:.12g}', f'{y:.12g}'
                if float(xf) <= last:
                    fail(where, 'x coordinates are too close together')
                parsed.append(f'{xf}/{yf}')
                last = float(xf)
            return ' '.join(parsed)
        path = local_file(value, where, base or Path.cwd())
        if path.suffix.lower() != '.cube' or path.stat().st_size > 32 * 1024 * 1024:
            fail(where, 'expected a local .cube LUT no larger than 32 MiB')
        return path
    _, lo, hi = rule
    return number(value, where, lo, hi)


def effects(value, where, catalog, base=None):
    aliases = fx.AUDIO_ALIASES if catalog is AUDIO_EFFECTS else fx.VIDEO_ALIASES
    result = []
    for i, item in enumerate(array(value, where)):
        p = f'{where}[{i}]'
        item = {'name': item} if isinstance(item, str) else obj(item, p, 'name params')
        name = item.get('name')
        if isinstance(name, str):
            name = re.sub(r'[^a-z0-9]+', '-', name.casefold()).strip('-')
            name = aliases.get(name, name)
        if catalog is VIDEO_EFFECTS and isinstance(name, str) and name in fx.KEYING:
            fail(p + '.name', 'keying requires an overlay; use overlay-fx')
        name = choice(name, p + '.name', catalog)
        options, _ = catalog[name]
        params = obj(item.get('params', {}), p + '.params', ' '.join(options))
        values = {}
        for key, rule in options.items():
            where_param = f'{p}.params.{key}'
            if key in params:
                values[key] = effect_param(params[key], where_param, rule, base)
            elif not isinstance(rule, fx.TextParam):
                values[key] = rule[0]
            elif rule.default is None:
                fail(where_param, 'required parameter')
            else:
                values[key] = effect_param(rule.default, where_param, rule, base)
        if name == 'find-edges' and values['high'] < values['low']:
            fail(p + '.params.high', 'must be greater than or equal to low')
        result.append((name, values))
    return result


def frames(seconds, fps):
    return max(1, math.floor(seconds * fps + .5))


def time_range(item, where, start_key='start', end_key='end', limit=600):
    start = number(item.get(start_key, 0), f'{where}.{start_key}', 0, limit)
    end = number(item[end_key], f'{where}.{end_key}', .001, limit) if end_key in item else None
    if end is not None and end <= start:
        fail(f'{where}.{end_key}', f'must be after {start_key}')
    return start, end


def validate_layers(raw, where, base):
    overlays, sounds, cues = [], [], []
    for i, item in enumerate(array(raw.get('overlays', []), where + '.overlays', 8)):
        p = f'{where}.overlays[{i}]'
        item = obj(item, p, 'type path x y x_to y_to width opacity start end effects')
        window = time_range(item, p)
        motion = {k: number(item[k], p + '.' + k, 0, 1) for k in ('x_to', 'y_to') if k in item}
        if motion and window[1] is None:
            fail(p + '.end', 'required for animated position')
        overlays.append(dict(path=local_file(item.get('path'), p + '.path', base), window=window,
                             kind=choice(item.get('type', 'image'), p + '.type', ('image', 'video')),
                             effects=effects(item.get('effects', []), p + '.effects', OVERLAY_EFFECTS, base),
                             **motion, **{k: number(item.get(k, val), p + '.' + k, lo, 1)
                                         for k, val, lo in (('x', .65, 0), ('y', .05, 0), ('width', .3, .01), ('opacity', 1, 0))}))
    for i, item in enumerate(array(raw.get('sounds', []), where + '.sounds', 8)):
        p = f'{where}.sounds[{i}]'
        item = obj(item, p, 'path at in out volume effects')
        sounds.append(dict(path=local_file(item.get('path'), p + '.path', base),
                           trim=time_range(item, p, 'in', 'out', 86400),
                           at=number(item.get('at', 0), p + '.at', 0, 600),
                           volume=number(item.get('volume', 1), p + '.volume', 0, 4),
                           effects=effects(item.get('effects', []), p + '.effects', AUDIO_EFFECTS)))
    for i, item in enumerate(array(raw.get('captions', []), where + '.captions')):
        p = f'{where}.captions[{i}]'
        item = obj(item, p, 'start end text')
        start, end = time_range(item, p)
        if end is None:
            fail(p + '.end', 'a caption needs an end time')
        cues.append((start, end, string(item.get('text'), p + '.text')))
    return overlays, sounds, cues


def validate_captions(raw, base):
    raw = {'mode': raw} if isinstance(raw, str) else obj(raw, 'captions', 'mode auto lang file size margin')
    mode = choice(raw.get('mode', 'soft'), 'captions.mode', ('off', 'soft', 'burn', 'both'))
    auto = raw.get('auto', False)
    if not isinstance(auto, bool):
        fail('captions.auto', 'expected true or false')
    lang = raw.get('lang', 'und')
    if not isinstance(lang, str) or not re.fullmatch(r'[a-z]{3}', lang):
        fail('captions.lang', 'use a three-letter lowercase ISO 639 code such as eng, fra or und')
    path = local_file(raw['file'], 'captions.file', base) if 'file' in raw else None
    return dict(mode=mode, auto=auto, lang=lang, file=path, cues=read_srt(path) if path else [],
                size=number(raw.get('size', 22), 'captions.size', 8, 72, True),
                margin=number(raw.get('margin', 18), 'captions.margin', 0, 100, True))


def validate(spec, base_dir=None, *, export_size=None):
    """Validate a storyboard without rendering; return its normalized model."""
    base = Path(base_dir or '.').resolve()
    spec = obj(spec, 'project', 'width height fps scenes audio music lang font export_size captions')
    w = number(spec.get('width', 1280), 'width', 64, 3840, True)
    h = number(spec.get('height', 720), 'height', 64, 3840, True)
    if w % 2 or h % 2:
        fail('width/height', 'H.264 requires even dimensions')
    mode = choice(spec.get('export_size', 'auto'), 'export_size', EXPORT_MODES)
    if export_size is not None:
        mode = choice(export_size, 'export_size override', EXPORT_MODES)
    hd = EXPORT_SIZES['720p']
    output_size = hd if mode == 'auto' and w <= hd[0] and h <= hd[1] else EXPORT_SIZES.get(mode, (w, h))
    fps = number(spec.get('fps', 30), 'fps', 1, 60, True)
    lang = string(spec.get('lang', 'en'), 'lang', 16)
    font = local_file(spec['font'], 'font', base) if 'font' in spec else None
    raw_scenes = array(spec.get('scenes'), 'scenes', 64)
    if not raw_scenes:
        fail('scenes', 'add at least one scene')
    scenes = []
    for i, raw in enumerate(raw_scenes):
        p = f'scenes[{i}]'
        raw = obj(raw, p, 'duration bg title texts narration effects transition overlays sounds captions chapter')
        duration = raw.get('duration')
        if duration is not None:
            duration = frames(number(duration, p + '.duration', .001, 600), fps)
        bg = raw.get('bg', {})
        bg = {'color': bg} if isinstance(bg, str) else obj(bg, p + '.bg', 'type color from to colors path in out speed audio volume')
        kind = choice(bg.get('type', 'solid'), p + '.bg.type', ('solid', 'gradient', 'image', 'video'))
        allowed = {'solid': 'color', 'gradient': 'from to colors', 'image': 'path', 'video': 'path in out speed audio volume'}
        obj(bg, p + '.bg', 'type ' + allowed[kind])
        if 'colors' in bg:
            number(bg['colors'], p + '.bg.colors', 2, 2, True)
        if kind == 'solid':
            bg = (kind, color(bg.get('color', '#101827'), p + '.bg.color'))
        elif kind == 'gradient':
            bg = (kind, color(bg.get('from', '#10131f'), p + '.bg.from'), color(bg.get('to', '#2b3a67'), p + '.bg.to'))
        else:
            path = local_file(bg.get('path'), p + '.bg.path', base)
            if kind == 'video':
                trim = time_range(bg, p + '.bg', 'in', 'out', 86400)
                speed = number(bg.get('speed', 1), p + '.bg.speed', .25, 4)
                audio_enabled = bg.get('audio', False)
                if not isinstance(audio_enabled, bool):
                    fail(p + '.bg.audio', 'expected true or false')
                if 'volume' in bg and not audio_enabled:
                    fail(p + '.bg.volume', 'enable clip audio first')
                gain = number(bg.get('volume', 1), p + '.bg.volume', 0, 4)
                bg = (kind, path, trim, speed, audio_enabled, gain)
            else:
                bg = (kind, path)
        texts = []
        entries = array(raw.get('texts', []), p + '.texts')
        has_title = 'title' in raw
        if has_title:
            entries = [{'text': raw['title']}, *entries]
        for j, title in enumerate(entries):
            t = p + '.title' if has_title and j == 0 else f'{p}.texts[{j - has_title}]'
            title = obj(title, t, 'text size color x y bold start end box')
            window = time_range(title, t)
            box = color(title['box'], t + '.box') if 'box' in title else None
            bold = title.get('bold', False)
            if not isinstance(bold, bool):
                fail(t + '.bold', 'expected true or false')
            texts.append((string(title.get('text'), t + '.text'),
                          number(title.get('size', max(16, h // 14)), t + '.size', 1, 1024, True),
                          color(title.get('color', '#fff'), t + '.color'),
                          *(number(title[k], t + '.' + k, 0, 1) if k in title else None for k in ('x', 'y')),
                          bold, window, box))
        narr = raw.get('narration')
        if isinstance(narr, str):
            narr = {'text': narr}
        if narr is not None:
            n = p + '.narration'
            narr = obj(narr, n, 'text lang voice steps speed pad_before pad_after volume effects')
            if 'steps' in narr:
                number(narr['steps'], n + '.steps', TTS_STEPS, TTS_STEPS, True)
            narr = dict(text=string(narr.get('text'), n + '.text'),
                        lang=string(narr.get('lang', lang), n + '.lang', 16),
                        voice=string(narr.get('voice', 'F2'), n + '.voice', 16),
                        speed=number(narr.get('speed', 1.05), n + '.speed', .7, 2),
                        **{k: number(narr.get(k, default), n + '.' + k, 0, 4 if k == 'volume' else 30)
                           for k, default in (('pad_before', .35), ('pad_after', .5), ('volume', 1))},
                        effects=effects(narr.get('effects', []), n + '.effects', AUDIO_EFFECTS))
        tr = raw.get('transition', 'cut')
        tr = {'type': tr} if isinstance(tr, str) else obj(tr, p + '.transition', 'type duration')
        name = choice(tr.get('type', 'cut'), p + '.transition.type', TRANSITIONS)
        overlap = 0 if name == 'cut' else frames(number(tr.get('duration', .5), p + '.transition.duration', .001, 10), fps)
        if overlap and i == len(raw_scenes) - 1:
            fail(p + '.transition', 'the last scene has no next scene')
        if duration is None and narr is None and kind == 'video' and bg[2][1] is not None:
            seconds = (bg[2][1] - bg[2][0]) / bg[3]
            duration = frames(number(seconds, p + '.bg.out', .001, 600), fps)
        overlays, sounds, cues = validate_layers(raw, p, base)
        scenes.append(dict(duration=duration, bg=bg, texts=texts, narration=narr,
                           overlays=overlays, sounds=sounds, captions=cues,
                           chapter=string(raw['chapter'], p + '.chapter', 240) if 'chapter' in raw else None,
                           effects=effects(raw.get('effects', []), p + '.effects', VIDEO_EFFECTS, base),
                           transition=TRANSITIONS[name], overlap=overlap))
    audio = obj(spec.get('audio', {}), 'audio', 'music volume effects')
    if 'music' in spec and 'music' in audio:
        fail('audio.music', 'set music either here or at the project level, not both')
    music = audio.get('music', spec.get('music'))
    if music is None and ('volume' in audio or 'effects' in audio):
        fail('audio.music', 'music is required for music volume or effects')
    if sum(len(scene['sounds']) for scene in scenes) > 128:
        fail('scenes', 'use at most 128 sound clips per project')
    plan = dict(width=w, height=h, fps=fps, scenes=scenes, font=font, output_size=output_size,
                captions=validate_captions(spec.get('captions', {}), base),
                music=None if music is None else local_file(music, 'audio.music', base),
                volume=number(audio.get('volume', .18), 'audio.volume', 0, 4),
                effects=effects(audio.get('effects', []), 'audio.effects', AUDIO_EFFECTS))
    for i, scene in enumerate(scenes):
        if scene['duration'] is not None or scene['narration'] is None:
            count = scene['duration'] or frames(3, fps)
            check_overlap(scenes, i, count)
            check_layer_times(scene, i, count / fps)
        if scene['duration'] is not None and scene['narration']:
            if scene['narration']['pad_before'] >= scene['duration'] / fps:
                fail(f'scenes[{i}].narration.pad_before', 'must be shorter than the scene')
    return plan


def check_layer_times(scene, i, length):
    for j, (start, _, _) in enumerate(scene['captions']):
        if start >= length:
            fail(f'scenes[{i}].captions[{j}].start', 'caption starts after the scene')
    for j, layer in enumerate(scene['sounds']):
        if layer['at'] >= length:
            fail(f'scenes[{i}].sounds[{j}].at', 'sound starts after the scene')
    for j, layer in enumerate(scene['overlays']):
        if layer['window'][0] >= length:
            fail(f'scenes[{i}].overlays[{j}].start', 'overlay starts after the scene')


def check_overlap(scenes, i, length):
    incoming = scenes[i - 1]['overlap'] if i else 0
    if incoming + scenes[i]['overlap'] >= length:
        fail(f'scenes[{i}].transition', 'incoming and outgoing overlaps must leave at least one scene frame')


def supertonic_command():
    bundled = HERE / 'supertonic' / 'supertonic_tts.py'
    script = os.getenv('SUPERTONIC_TTS') or str(bundled if bundled.is_file()
                                                 else Path.home() / 'supertonic/supertonic_tts.py')
    if not Path(script).is_file():
        if os.getenv('SUPERTONIC_TTS'):
            return None
        script = shutil.which('supertonic_tts.py') or shutil.which('supertonic_tts')
    if not script:
        return None
    python = os.getenv('SUPERTONIC_PYTHON')
    if python:
        python = shutil.which(os.path.expanduser(python))
        if not python:
            return None
        return [python, script]
    # The setup script installs the engine into this venv. Prefer it over the
    # wrapper's shebang, which may point at a system Python without the deps.
    venv = Path.home() / '.local/share/pipx/venvs/supertonic/bin/python'
    if venv.is_file():
        return [str(venv), script]
    if os.access(script, os.X_OK):
        return [script]
    return [sys.executable, script]


def run(cmd, label, verbose=False, timeout=None, cwd=None):
    if verbose:
        import shlex
        print(f'[vidterminal] {label}: {shlex.join([str(a) for a in cmd])}', file=sys.stderr)
    try:
        result = subprocess.run(cmd, cwd=cwd, stdin=subprocess.DEVNULL, capture_output=True,
                                text=True, encoding='utf-8', errors='replace', timeout=timeout, check=False)
    except (OSError, subprocess.TimeoutExpired) as exc:
        raise RuntimeError(f'{label}: {exc}') from exc
    if result.returncode:
        details = (result.stderr.strip() or result.stdout.strip())[-2400:]
        raise RuntimeError(f'{label} failed (exit {result.returncode}): {details}')
    return result.stdout


def ffmpeg(args, label, verbose=False, cwd=None, threads=1):
    # Scene and transition renders use -filter_complex, so only that graph gets extra threads.
    return run(['ffmpeg', '-hide_banner', '-loglevel', 'error', '-nostdin', '-y',
                '-filter_threads', '1', '-filter_complex_threads', str(threads), *args],
               label, verbose, cwd=cwd)


def cpu_count():
    try:
        return max(1, len(os.sched_getaffinity(0)))
    except (AttributeError, OSError):
        return max(1, os.cpu_count() or 1)


def job_count(text):
    try:
        value = int(text)
    except ValueError:
        value = 0
    if not 1 <= value <= 64:
        raise argparse.ArgumentTypeError('expected an integer between 1 and 64')
    return value


def default_jobs():
    value = os.getenv('VIDTERMINAL_JOBS')
    if value:
        try:
            return number(int(value), 'VIDTERMINAL_JOBS', 1, 64, True)
        except ValueError:
            fail('VIDTERMINAL_JOBS', 'expected an integer between 1 and 64')
    return min(cpu_count(), 16)


def probe_duration(path):
    output = run(['ffprobe', '-v', 'error', '-show_entries', 'format=duration', '-of',
                  'default=nw=1:nk=1', path], f'Probe {path.name}', timeout=60)
    try:
        duration = float(output.strip())
    except ValueError:
        duration = 0
    if not math.isfinite(duration) or duration <= 0:
        raise RuntimeError(f'{path.name}: could not determine media duration')
    return duration


def effect_filters(items, catalog, duration):
    for name, params in items:
        values = dict(params)
        if name == 'fade-out' and values.get('start') is None:
            values['start'] = max(0, duration - values['duration'])
        if name == 'de-hummer':
            yield ','.join(f'bandreject=f={values["freq"]*i}:t=q:w={values["q"]}' for i in range(1, 5))
        elif name == 'multitap-delay':
            delays = '|'.join(str(values['delay_ms']*i) for i in range(1, 4))
            gains = '|'.join(f'{values["decay"]**i:.6f}' for i in range(1, 4))
            yield f'aecho=0.8:0.65:{delays}:{gains}'
        else:
            yield catalog[name][1].format(**values)


def synthesize(narr, index, work, command, verbose):
    text = work / f'narration-{index}.txt'
    text.write_text(narr['text'], encoding='utf-8')
    raw = work / f'speech-{index}.wav'
    run([*command, '--input-file', text, '--lang', narr['lang'], '--voice', narr['voice'],
         '--steps', str(TTS_STEPS), '--speed', str(narr['speed']), '--no-play', '--output', raw],
        f'Scene {index + 1} Supertonic narration ({narr["lang"]})', verbose, timeout=600)
    duration = probe_duration(raw)
    if duration > 600:
        fail(f'scenes[{index}].narration', 'speech is longer than 600 seconds; split it across scenes')
    current = raw
    pending = []
    batches = []
    for effect in narr['effects']:
        if effect[0] == 'fade-out' and effect[1]['start'] is None and pending:
            batches.append(pending)
            pending = []
        pending.append(effect)
    batches.append(pending)
    for j, batch in enumerate(batches):
        processed = work / f'narration-{index}-{j}.wav'
        chain = [*effect_filters(batch, AUDIO_EFFECTS, duration), f'volume={narr["volume"]}' if j == len(batches) - 1 else 'anull']
        ffmpeg(['-i', current, '-map', '0:a:0', '-af', ','.join(chain), '-t', '601',
                '-ac', '2', '-ar', '48000', '-c:a', 'pcm_f32le', processed], f'Scene {index + 1} audio effects', verbose)
        current = processed
        duration = probe_duration(current)
        if duration > 600:
            fail(f'scenes[{index}].narration', 'processed speech exceeds 600 seconds')
    return current, duration


def find_font():
    if shutil.which('fc-match'):
        path = run(['fc-match', '-f', '%{file}', 'sans-serif'], 'Find system font', timeout=10)
        if Path(path).is_file():
            return Path(path)
    if sys.platform == 'darwin':
        for name in ('Supplemental/Arial.ttf', 'Helvetica.ttc'):
            path = Path('/System/Library/Fonts') / name
            if path.is_file():
                return path
    for path in Path('/usr/share/fonts').rglob('*.ttf'):
        if path.is_file():
            return path
    return None


def enabled(window):
    start, end = window
    condition = f'gte(t,{start})' if start else '1'
    if end is not None:
        condition += f'*lt(t,{end})'
    return '' if condition == '1' else f":enable='{condition}'"


def overlay_position(layer, axis, extent):
    val = layer[axis]
    target = layer.get(axis + '_to')
    if target is None:
        return f'{val}*{extent}'
    start, end = layer['window']
    return f"'({val}+({target}-{val})*clip((t-{start})/{end-start},0,1))*{extent}'"


def input_seek(path, start):
    return ['-ss', str(start), '-i', path] if start else ['-i', path]


def sound_clip(path, trim, speed, gain, filters, length, output, verbose):
    start, end = trim
    source_length = min(length * speed, end - start) if end is not None else length * speed
    chain = [f'atrim=duration={source_length:.9f}', 'asetpts=PTS-STARTPTS']
    tempo = speed
    while tempo < .5 or tempo > 2:
        factor = .5 if tempo < .5 else 2
        chain.append(f'atempo={factor}')
        tempo /= factor
    if tempo != 1:
        chain.append(f'atempo={tempo}')
    chain += [*effect_filters(filters, AUDIO_EFFECTS, source_length / speed), f'volume={gain}']
    ffmpeg([*input_seek(path, start), '-map', '0:a:0', '-af', ','.join(chain), '-t', str(length),
            '-ac', '2', '-ar', '48000', '-c:a', 'pcm_f32le', output], f'Prepare audio from {path.name}', verbose)
    return output


def video_effect_filters(items, catalog, w, h, fps, count, work, prefix):
    for j, (name, params) in enumerate(items):
        if name == 'kenburns':
            z = f'1+{params["zoom"] - 1}*min(on/{max(1, count - 1)},1)'
            yield f"zoompan=z='{z}':x='iw/2-iw/zoom/2':y='ih/2-ih/zoom/2':d=1:s={w}x{h}:fps={fps}"
        elif name == 'lut':
            filename = f'lut-{prefix}-{j}.cube'
            shutil.copyfile(params['file'], work / filename)
            yield f'lut3d=file={filename}:interp={params["interp"]}'
        elif name == 'tint':
            amount = params['amount']
            luma = '(0.2126*r(X,Y)+0.7152*g(X,Y)+0.0722*b(X,Y))'
            channels = []
            for k, channel in enumerate('rgb'):
                low = int(params['black'][2 + 2*k:4 + 2*k], 16)
                high = int(params['white'][2 + 2*k:4 + 2*k], 16)
                channels.append(f"{channel}='{1-amount}*{channel}(X,Y)+{amount}*({low}+({high}-{low})*{luma}/255)'")
            yield 'format=gbrap,geq=' + ':'.join(channels) + ":a='alpha(X,Y)'"
        elif name == 'unsharp-mask':
            size = 2 * round(params['radius']) + 1
            yield f'unsharp={size}:{size}:{params["amount"]}:5:5:0'
        elif name == 'rgb-curves':
            yield f'curves=preset={params["preset"]}' + ''.join(
                f":{k}='{params[k]}'" for k in ('master', 'red', 'green', 'blue') if params[k])
        elif name == 'posterize':
            intervals = round(params['levels']) - 1
            expr = f"'floor(val*{intervals}/255+0.5)*255/{intervals}'"
            yield f'format=rgb24,lutrgb=r={expr}:g={expr}:b={expr}'
        elif name == 'posterize-time':
            rate = params['fps']
            if rate < fps:
                yield (f"select='eq(n,0)+gt(floor(n*{rate}/{fps}),floor((n-1)*{rate}/{fps}))',"
                       f'fps={fps}:start_time=0:round=up:eof_action=pass')
        elif name == 'crop':
            left, right, top, bottom = (params[k] for k in ('left', 'right', 'top', 'bottom'))
            yield (f"crop=w='max(2,trunc(iw*(1-{left}-{right})/2)*2)':h='max(2,trunc(ih*(1-{top}-{bottom})/2)*2)':"
                   f'x=iw*{left}:y=ih*{top},scale={w}:{h},setsar=1')
        else:
            yield from effect_filters([(name, params)], catalog, count / fps)


def export_filters(plan):
    w, h = plan['output_size']
    if (w, h) == (plan['width'], plan['height']):
        return []
    return [f'scale={w}:{h}:flags=neighbor:force_original_aspect_ratio=decrease:'
            f'force_divisible_by=2,setsar=1,pad={w}:{h}:(ow-iw)/2:(oh-ih)/2']


def burn_filters(plan, burn):
    """Burn captions into a segment that starts at a timeline frame; burn is (srt name, frame) or None."""
    if not burn:
        return []
    name, start = burn
    caption = plan['captions']
    style = f'Alignment=2,FontSize={caption["size"]},MarginV={caption["margin"]},Outline=2,Shadow=0'
    return [f'setpts=PTS+{start}/({plan["fps"]}*TB)', f"subtitles=filename={name}:force_style='{style}'",
            'setpts=PTS-STARTPTS']


def scene_video(scene, i, plan, work, font, verbose, incoming=0, threads=1, burn=None):
    """Render one scene as its final-size body plus lossless transition head/tail clips."""
    w, h, fps = (plan[k] for k in ('width', 'height', 'fps'))
    count = scene['duration']
    duration = count / fps
    kind, *bg = scene['bg']
    size = f'{w}x{h}'
    # Generate color and gradient backgrounds inside the graph rather than with -f lavfi:
    # a lavfi input ignores -filter_threads and oversubscribes the CPU when scenes run in parallel.
    src, picture = [], '[0:v]'
    if kind == 'solid':
        picture = f'color=c={bg[0]}:s={size}:r={fps},'
    elif kind == 'gradient':
        picture = f'gradients=s={size}:r={fps}:n=2:c0={bg[0]}:c1={bg[1]},'
    elif kind == 'image':
        src = ['-f', 'image2', '-pattern_type', 'none', '-loop', '1', '-framerate', str(fps), '-i', bg[0]]
    else:
        src = input_seek(bg[0], bg[1][0])
    first_layer = len(src) > 0  # input index of the first overlay
    filters = []
    if kind == 'video':
        trim, speed = bg[1:3]
        if trim[1] is not None:
            filters.append(f'trim=duration={trim[1] - trim[0]:.9f}')
        filters.append(f'setpts=(PTS-STARTPTS)/{speed}')
    if kind in ('image', 'video'):
        filters += [f'fps={fps}:start_time=0:eof_action=pass',
                    f"scale=w='max(2,trunc(min({w},{h}*dar)/2)*2)':h='max(2,trunc(min({h},{w}/dar)/2)*2)'",
                    f'pad={w}:{h}:(ow-iw)/2:(oh-ih)/2', f'tpad=stop_mode=clone:stop_duration={duration}']
    filters += ['setsar=1', 'format=yuv420p']
    filters += list(video_effect_filters(scene['effects'], VIDEO_EFFECTS, w, h, fps, count, work, f'{i}-picture'))
    titles = []
    for j, (text, font_size, fg, x, y, bold, window, box) in enumerate(scene['texts']):
        filename = f'title-{i}-{j}.txt'
        (work / filename).write_text(text, encoding='utf-8')
        titles.append(f'drawtext=fontfile={font}:textfile={filename}:expansion=none:'
                      f'fontsize={font_size}:fontcolor={fg}:x={"(w-text_w)/2" if x is None else f"{x}*w"}:'
                      f'y={"(h-text_h)/2" if y is None else f"{y}*h"}'
                      + (f':borderw=1:bordercolor={fg}' if bold else '')
                      + (f':box=1:boxcolor={box}@0.85:boxborderw={max(2, font_size//6)}' if box else '')
                      + enabled(window))
    if scene['overlays']:
        graph = [picture + ','.join(filters) + '[base0]']
        for j, layer in enumerate(scene['overlays'], 1):
            is_video = layer['kind'] == 'video'
            src += ['-i', layer['path']] if is_video else ['-f', 'image2', '-pattern_type', 'none', '-i', layer['path']]
            width = max(2, round(w * layer['width'] / 2) * 2)
            start = layer['window'][0] if is_video else 0
            layer_filters = [f'setpts=PTS-STARTPTS+{start}/TB', f'scale={width}:-2', 'format=rgba',
                             *video_effect_filters(layer['effects'], OVERLAY_EFFECTS, w, h, fps, count, work, f'{i}-overlay-{j}'),
                             'format=rgba', f'colorchannelmixer=aa={layer["opacity"]}']
            graph.append(f'[{j - 1 + first_layer}:v]' + ','.join(layer_filters) + f'[overlay{j}]')
            x, y = overlay_position(layer, 'x', 'W'), overlay_position(layer, 'y', 'H')
            tail = ':eof_action=pass:repeatlast=0' if is_video else ''
            graph.append(f'[base{j-1}][overlay{j}]overlay=x={x}:y={y}{tail}'
                         f'{enabled(layer["window"])}[base{j}]')
        graph.append(f'[base{len(scene["overlays"])}]' + ','.join(titles or ['null']) + '[focus]')
    else:
        graph = [picture + ','.join(filters + titles) + '[focus]']
    # Only overlapping frames are blended later; the body is encoded once at export size.
    body_end = count - scene['overlap']
    parts = [(name, a, b) for name, a, b in (('head', 0, incoming), ('body', incoming, body_end),
                                             ('tail', body_end, count)) if b > a]
    graph.append(f'[focus]trim=end_frame={count},split={len(parts)}' + ''.join(f'[{n}]' for n, *_ in parts))
    outputs = []
    for name, a, b in parts:
        chain = [f'trim=start_frame={a}:end_frame={b}', 'setpts=PTS-STARTPTS']
        if name == 'body':
            chain += export_filters(plan) + burn_filters(plan, burn)
        graph.append(f'[{name}]' + ','.join(chain) + f'[{name}-out]')
        # Segments are joined by stream copy; avoid B-frame reordering at clip boundaries.
        codec = [*ENCODE, '-bf', '0'] if name == 'body' else LOSSLESS
        outputs += ['-map', f'[{name}-out]', '-frames:v', str(b - a), *codec, '-threads', str(threads),
                    segment_path(work, i, name)]
    ffmpeg([*src, '-filter_complex', ';'.join(graph), *outputs], f'Render scene {i + 1}', verbose,
           cwd=work, threads=threads)
    return segment_path(work, i, 'body')


def segment_path(work, i, part):
    return work / (f'scene-{i}.mp4' if part == 'body' else f'scene-{i}-{part}.mkv')


def scene_transition(i, scene, plan, work, verbose, threads=1, burn=None):
    """Blend scene i's tail with scene i+1's head at canvas size, then scale like the bodies."""
    fps, overlap = plan['fps'], scene['overlap']
    graph = [f'[{n}:v]settb=1/{fps},setpts=N,format=yuv444p[s{n}]' for n in (0, 1)]
    graph.append(f'[s0][s1]xfade=transition={scene["transition"]}:duration={overlap/fps:.9f}:offset=0,'
                 + ','.join(['format=yuv420p', *export_filters(plan), *burn_filters(plan, burn)]) + '[out]')
    out = work / f'transition-{i}.mp4'
    ffmpeg(['-i', segment_path(work, i, 'tail'), '-i', segment_path(work, i + 1, 'head'),
            '-filter_complex', ';'.join(graph), '-map', '[out]', '-frames:v', str(overlap),
            *ENCODE, '-bf', '0', '-threads', str(threads), out], f'Render transition {i + 1}', verbose,
           cwd=work, threads=threads)
    return out


def assemble(clips, transitions, scenes, fps, work, verbose):
    """Join scene bodies and rendered transitions with stream copy."""
    segments = []
    for i, scene in enumerate(scenes):
        incoming = scenes[i - 1]['overlap'] if i else 0
        segments.append((clips[i], scene['duration'] - incoming - scene['overlap']))
        if scene['overlap']:
            segments.append((transitions[i], scene['overlap']))
    if len(segments) == 1:
        return segments[0][0]
    out = work / 'timeline.mp4'
    listing = work / 'clips.ffconcat'
    listing.write_text('ffconcat version 1.0\n' + ''.join(
        f"file '{clip.name}'\nduration {length/fps:.9f}\n" for clip, length in segments), encoding='ascii')
    ffmpeg(['-f', 'concat', '-i', listing, '-c:v', 'copy', out], 'Join scenes', verbose)
    return out


def write_chapters(path, chapters, fps, count):
    lines = [';FFMETADATA1']
    for i, (start, title) in enumerate(chapters):
        end = chapters[i + 1][0] if i + 1 < len(chapters) else count
        title = re.sub(r'([\\\\=;#])', r'\\\1', ' '.join(title.split()))
        lines += ['[CHAPTER]', f'TIMEBASE=1/{fps}', f'START={start}', f'END={end}', f'title={title}']
    path.write_text('\n'.join(lines) + '\n', encoding='utf-8')


def mux(video, events, plan, count, out, verbose, work, subtitles, chapters):
    duration = count / plan['fps']
    args = ['-i', video]
    graph = []
    for path, start, length in events:
        args += ['-i', path]
        i = len(graph) + 1
        graph.append(f'[{i}:a:0]atrim=duration={length:.9f},asetpts=PTS-STARTPTS,adelay={round(start*48000)}S:all=1[a{i}]')
    if plan['music']:
        # Loop in the filter graph, not with -stream_loop: in FFmpeg 9.1 a looping input intermittently
        # never finishes the mux, writing an ever-growing file. aloop buffers the bed, so only loop short beds.
        try:
            needs_loop = probe_duration(plan['music']) < duration
        except RuntimeError:
            needs_loop = True
        args += ['-i', plan['music']]
        i = len(graph) + 1
        af = [*(['aloop=loop=-1:size=2147483647'] if needs_loop else []),
              f'atrim=duration={duration:.9f}', 'asetpts=PTS-STARTPTS',
              *effect_filters(plan['effects'], AUDIO_EFFECTS, duration), f'volume={plan["volume"]}']
        graph.append(f'[{i}:a:0]{",".join(af)}[a{i}]')
    caption = plan['captions']
    soft = subtitles and caption['mode'] in ('soft', 'both')
    caption_index = len(graph) + 1
    if soft:
        args += ['-f', 'srt', '-i', 'captions.srt']
    if chapters:
        args += ['-f', 'ffmetadata', '-i', 'chapters.txt', '-map_chapters', str(caption_index + bool(soft))]
    if graph:
        sources = ''.join(f'[a{i}]' for i in range(1, len(graph) + 1))
        mix = f'amix=inputs={len(graph)}:normalize=0,' if len(graph) > 1 else ''
        graph.append(f'{sources}{mix}alimiter=limit=0.95:level=0:latency=1,apad,atrim=duration={duration:.9f}[audio]')
        args += ['-filter_complex', ';'.join(graph), '-map', '0:v:0', '-map', '[audio]',
                 '-ac', '2', '-ar', '48000', '-c:a', 'aac']
    else:
        args += ['-map', '0:v:0']
    if soft:
        args += ['-map', f'{caption_index}:s:0', '-c:s', 'mov_text', '-metadata:s:s:0',
                 f'language={caption["lang"]}', '-disposition:s:0', '0']
    # Segments are already scaled and captioned, so the picture is copied without re-encoding.
    ffmpeg([*args, '-c:v', 'copy', '-movflags', '+faststart', out], 'Write MP4', verbose, cwd=work)


def render(spec, out='out.mp4', workdir=None, verbose=False, quiet=False, *, base_dir=None, export_size=None, srt=None,
           jobs=None):
    """Render a storyboard and return the requested output path; raise on failure.

    jobs sets how many FFmpeg processes run at once (default: VIDTERMINAL_JOBS or the CPU count).
    """
    plan = validate(spec, base_dir, export_size=export_size)
    jobs = default_jobs() if jobs is None else number(jobs, 'jobs', 1, 64, True)
    target = Path(out).absolute()
    if target.suffix.lower() != '.mp4':
        fail('output', 'use an .mp4 filename')
    scenes, fps = plan['scenes'], plan['fps']
    assets = [plan['music'], plan['font'], plan['captions']['file'],
              *(s['bg'][1] for s in scenes if s['bg'][0] in ('image', 'video')),
              *(layer['path'] for s in scenes for layer in s['overlays'] + s['sounds'])]
    if target.resolve() in assets:
        fail('output', 'cannot overwrite a project input')
    sidecar = Path(srt).absolute() if srt else None
    if sidecar and (sidecar.suffix.lower() != '.srt' or sidecar.resolve() in [*assets, target.resolve()]):
        fail('srt', 'use an .srt filename that does not overwrite a project input or MP4')
    for binary in ('ffmpeg', 'ffprobe'):
        if not shutil.which(binary):
            raise RuntimeError(f'{binary} not found on PATH; install FFmpeg')
    tts = supertonic_command()
    if any(s['narration'] for s in scenes) and not tts:
        raise RuntimeError('Supertonic not found; install ~/supertonic/supertonic_tts.py or set SUPERTONIC_TTS and optionally SUPERTONIC_PYTHON')
    font = None
    if any(s['texts'] for s in scenes):
        font = plan['font'] or find_font()
        if font is None:
            raise RuntimeError('No title font found; install a font or set the project font path')
    if workdir:
        Path(workdir).mkdir(parents=True, exist_ok=True)
        work = Path(tempfile.mkdtemp(prefix='vidterminal-', dir=workdir)).resolve()
        print(f'[vidterminal] keeping intermediate files in {work}', file=sys.stderr)
        render_project(plan, target, work, tts, font, verbose, sidecar, jobs)
    else:
        with tempfile.TemporaryDirectory(prefix='vidterminal-') as tmp:
            render_project(plan, target, Path(tmp).resolve(), tts, font, verbose, sidecar, jobs)
    if not quiet:
        print(f'[vidterminal] wrote {out}')
    return str(out)


def render_project(plan, target, work, tts, font, verbose, sidecar, jobs=1):
    font_name = None
    if font:
        font_name = 'title-font' + (font.suffix if font.suffix.lower() in ('.ttf', '.ttc', '.otf') else '.ttf')
        shutil.copyfile(font, work / font_name)
    # Narration stays sequential (it sets scene lengths); FFmpeg work for known scenes starts at once.
    # Split the CPUs between the processes that can actually run concurrently.
    jobs = min(jobs, len(plan['scenes']))
    threads = max(1, cpu_count() // jobs)
    pool = concurrent.futures.ThreadPoolExecutor(max_workers=jobs, thread_name_prefix='vidterminal')
    pending = []
    try:
        video, events, chapters, cursor, srt_text = plan_and_render(
            plan, work, tts, font_name, verbose, sidecar, pool, pending, threads)
    except BaseException:
        for job in pending:
            job.cancel()
        raise
    finally:
        pool.shutdown(wait=True)
    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.vidterminal-', dir=target.parent) as staging:
        result = Path(staging) / 'output.mp4'
        mux(video, events, plan, cursor, result, verbose, work, bool(srt_text), bool(chapters))
        if sidecar:
            sidecar.parent.mkdir(parents=True, exist_ok=True)
            with tempfile.TemporaryDirectory(prefix='.vidterminal-', dir=sidecar.parent) as substage:
                staged = Path(substage) / 'captions.srt'
                staged.write_text(srt_text, encoding='utf-8')
                os.replace(staged, sidecar)
        os.replace(result, target)


def raise_failed(jobs, wait=False):
    """Re-raise the first failure in submission order; optionally wait for all jobs."""
    for job in jobs:
        if wait or job.done():
            job.result()


def plan_and_render(plan, work, tts, font_name, verbose, sidecar, pool, pending, threads):
    scenes, fps = plan['scenes'], plan['fps']
    events, chapters, cursor = [], [], 0
    clips = []
    starts = []  # timeline frame where each scene's outgoing transition begins
    caption = plan['captions']
    burning = caption['mode'] in ('burn', 'both')
    cues = list(caption['cues'])
    for i, scene in enumerate(scenes):
        start = cursor / fps
        if scene['chapter']:
            chapters.append((cursor, scene['chapter']))
        narr = scene['narration']
        if narr:
            path, seconds = synthesize(narr, i, work, tts, verbose)
            before, after = narr['pad_before'], narr['pad_after']
            if scene['duration'] is None:
                scene['duration'] = math.ceil((before + seconds + after) * fps)
            length = scene['duration'] / fps - before
            if length <= 0:
                fail(f'scenes[{i}].narration.pad_before', 'must be shorter than the scene')
            if seconds > length + 1 / 48000:
                print(f'[vidterminal] scene {i + 1}: narration will be trimmed; omit duration to fit speech', file=sys.stderr)
            events.append((path, start + before, length))
            if caption['auto'] and not scene['captions']:
                end = start + before + length
                cues.extend((left, min(end, right), text) for left, right, text in
                            speech_cues(narr['text'], start + before, seconds) if left < end)
        scene['duration'] = scene['duration'] or frames(3, fps)
        check_overlap(scenes, i, scene['duration'])
        length = scene['duration'] / fps
        check_layer_times(scene, i, length)
        for left, right, text in scene['captions']:
            cues.append((start + left, start + min(length, right), text))
        if scene['bg'][0] == 'video' and scene['bg'][4]:
            _, clip, trim, speed, _, gain = scene['bg']
            wave = work / f'clip-audio-{i}.wav'
            pending.append(pool.submit(sound_clip, clip, trim, speed, gain, [], length, wave, verbose))
            events.append((wave, start, length))
        for j, layer in enumerate(scene['sounds']):
            available = length - layer['at']
            wave = work / f'sound-{i}-{j}.wav'
            pending.append(pool.submit(sound_clip, layer['path'], layer['trim'], 1, layer['volume'],
                                       layer['effects'], available, wave, verbose))
            events.append((wave, start + layer['at'], available))
        incoming = scenes[i - 1]['overlap'] if i else 0
        burn = None
        if burning:
            # Later scenes only add cues that start after this body ends, so the cues known now are final here.
            partial = make_srt(cues, math.inf)
            if partial:
                (work / f'captions-{i}.srt').write_text(partial, encoding='utf-8')
                burn = (f'captions-{i}.srt', cursor + incoming)
        clips.append(pool.submit(scene_video, scene, i, plan, work, font_name, verbose, incoming, threads, burn))
        pending.append(clips[-1])
        raise_failed(pending)
        cursor += scene['duration'] - scene['overlap']
        starts.append(cursor)
    srt_text = make_srt(cues, cursor / fps) if sidecar or caption['mode'] != 'off' else ''
    if srt_text:
        (work / 'captions.srt').write_text(srt_text, encoding='utf-8')
    if chapters:
        write_chapters(work / 'chapters.txt', chapters, fps, cursor)
    raise_failed(pending, wait=True)
    transitions = {i: pool.submit(scene_transition, i, scene, plan, work, verbose, threads,
                                  ('captions.srt', starts[i]) if burning and srt_text else None)
                   for i, scene in enumerate(scenes) if scene['overlap']}
    pending.extend(transitions.values())
    raise_failed(pending, wait=True)
    video = assemble([job.result() for job in clips], {i: job.result() for i, job in transitions.items()},
                     scenes, fps, work, verbose)
    return video, events, chapters, cursor, srt_text


def compile_film(script, *, base_dir=None, source='<film>'):
    """Parse and validate DSL source; return its JSON-compatible storyboard."""
    film = parse_film(script, source)
    try:
        validate(film.spec, base_dir)
    except ValueError as exc:
        raise film.error(str(exc)) from None
    return film.spec


def render_film(script, out='out.mp4', *, base_dir=None, source='<film>', **kwargs):
    """Render DSL source using the same renderer as render()."""
    film = parse_film(script, source)
    try:
        return render(film.spec, out, base_dir=base_dir, **kwargs)
    except ValueError as exc:
        raise film.error(str(exc)) from None


def inspect_project(spec, base_dir=None):
    """Describe known frame ranges without decoding assets or synthesizing narration."""
    plan = validate(spec, base_dir)
    fps = plan['fps']
    cursor = 0
    scenes = []
    for i, scene in enumerate(plan['scenes']):
        automatic = scene['duration'] is None and scene['narration'] is not None
        duration = None if automatic else scene['duration'] or frames(3, fps)
        end = cursor + duration if cursor is not None and duration is not None else None
        scenes.append(dict(scene=i + 1, title=spec['scenes'][i].get('title'),
                           chapter=scene['chapter'], start_frame=cursor, end_frame=end,
                           duration_frames=duration, duration_source='narration' if automatic else 'fixed',
                           transition_out_frames=scene['overlap'], background=scene['bg'][0],
                           has_narration=scene['narration'] is not None, titles=len(scene['texts']),
                           overlays=len(scene['overlays']), sounds=len(scene['sounds']),
                           manual_captions=len(scene['captions'])))
        cursor = end - scene['overlap'] if end is not None else None
    return dict(ok=True, fps=fps, canvas=[plan['width'], plan['height']], export_size=list(plan['output_size']),
                duration_frames=cursor, duration_seconds=None if cursor is None else cursor / fps,
                caption_mode=plan['captions']['mode'], scenes=scenes)


def inspect_film(script, *, base_dir=None, source='<film>'):
    film = parse_film(script, source)
    try:
        return inspect_project(film.spec, base_dir)
    except ValueError as exc:
        raise film.error(str(exc)) from None


def input_format(name, text, syntax):
    if syntax != 'auto':
        return syntax
    suffix = Path(name).suffix.lower()
    if suffix in ('.film', '.json'):
        return suffix[1:]
    return 'json' if text.lstrip('\ufeff \r\n\t').startswith(('{', '[')) else 'film'


def print_json(value):
    print(json.dumps(value, indent=2, ensure_ascii=False))


def catalog_json():
    def describe_rule(rule):
        if isinstance(rule, fx.TextParam):
            data = {'type': rule.kind, 'default': rule.default, 'required': rule.default is None}
            if rule.choices:
                data['choices'] = rule.choices
            return data
        default, lo, hi = rule
        return {'default': default, 'min': lo, 'max': hi}

    def describe(catalog):
        return {name: {key: describe_rule(rule) for key, rule in options.items()}
                for name, (options, _) in catalog.items()}
    return dict(video=describe(VIDEO_EFFECTS), audio=describe(AUDIO_EFFECTS), overlay=describe(OVERLAY_EFFECTS),
                aliases=dict(video=fx.VIDEO_ALIASES, audio=fx.AUDIO_ALIASES),
                transitions={'types': list(TRANSITIONS), 'default': 'cut', 'overlap_seconds_default': .5})


def doctor():
    status = {name: shutil.which(name) for name in ('ffmpeg', 'ffprobe')}
    font = find_font()
    status['font'] = str(font) if font else None
    status['supertonic'] = supertonic_command()
    if status['ffmpeg']:
        filters = run(['ffmpeg', '-hide_banner', '-filters'], 'List FFmpeg filters')
        encoders = run(['ffmpeg', '-hide_banner', '-encoders'], 'List FFmpeg encoders')
        status['filters'] = {name: bool(re.search(rf'^\s*[A-Z.]+\s+{name}\s', filters, re.M))
                             for name in ('drawtext', 'gradients', 'xfade', 'subtitles')}
        status['libx264'] = bool(re.search(r'^\s*[A-Z.]+\s+libx264\s', encoders, re.M))
    status['ready'] = bool(status['ffmpeg'] and status['ffprobe'] and status.get('libx264'))
    print_json(status)
    return 0 if status['ready'] else 1


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    if argv and argv[0] in ('filmcraft', 'filmcraft-ui'):
        try:
            return filmcraft_backend.launch(argv[1:], desktop=argv[0] == 'filmcraft-ui')
        except (OSError, RuntimeError) as exc:
            print(f'vidterminal: {exc}', file=sys.stderr)
            return 1
    parser = argparse.ArgumentParser(prog='vidterminal', description=__doc__)
    sub = parser.add_subparsers(dest='action', required=True)
    commands = {
        'make': 'make a one-scene video from a title and optional speech',
        'render': 'render a .film or JSON storyboard',
        'check': 'validate a storyboard and local file paths without rendering',
        'inspect': 'report storyboard frame ranges, layers and unresolved narration timing as JSON',
        'compile': 'validate a .film storyboard and print the equivalent JSON',
        'template': 'print a ready-to-render storyboard',
        'mcp': 'serve Vidterminal tools to coding agents over stdio',
        'guide': 'print the .film language and agent workflow reference',
        'effects': 'print effect names, parameters and transitions as JSON',
        'doctor': 'report installed rendering tools, font and Supertonic as JSON',
        'filmcraft': 'forward arguments to the optional FilmCraft engine CLI (including MCP)',
        'filmcraft-ui': 'start the optional FilmCraft desktop app',
        'filmcraft-status': 'report optional FilmCraft engine paths and version as JSON',
        'filmcraft-project': 'create an editable .fcproj sequence from local media in order',
    }
    for name, help_text in commands.items():
        cmd = sub.add_parser(name, help=help_text, description=help_text)
        if name in ('render', 'check', 'compile', 'inspect'):
            cmd.add_argument('spec', help='.film or JSON file, or - for stdin')
            cmd.add_argument('--format', choices=('auto', 'film', 'json'), default='auto',
                             help='input format (auto detects extension or stdin content)')
        if name in ('make', 'render'):
            cmd.add_argument('-o', '--out', default='out.mp4', help='output filename (default: out.mp4)')
            cmd.add_argument('--export-size', choices=EXPORT_MODES,
                             help='override storyboard export size (auto raises small projects to 720p)')
            cmd.add_argument('--srt', help='also write captions to this .srt file')
            cmd.add_argument('-v', '--verbose', action='store_true', help='log rendering commands to stderr')
            cmd.add_argument('--workdir', help='keep intermediates in a new subdirectory here')
            cmd.add_argument('-j', '--jobs', type=job_count, metavar='N',
                             help='FFmpeg processes to run at once (default: VIDTERMINAL_JOBS or CPU count)')
            cmd.add_argument('--json', action='store_true', help='report the result as JSON')
        if name == 'make':
            cmd.add_argument('title', help='title shown on screen')
            speech = cmd.add_mutually_exclusive_group()
            speech.add_argument('--say', help='optional narration text')
            speech.add_argument('--say-file', type=Path, help='read the narration from a UTF-8 text file')
            cmd.add_argument('--captions', choices=('off', 'soft', 'burn', 'both'),
                             help='automatically caption the narration with this mode')
            cmd.add_argument('--lang', default='en', help='Supertonic language code (default: en)')
            cmd.add_argument('--voice', default='F2', help='Supertonic voice (default: F2)')
            cmd.add_argument('--duration', type=float, help='scene duration in seconds (default: fit speech or 3s)')
            cmd.add_argument('--bg', default='#101827', help='background hex color')
        if name == 'filmcraft-project':
            cmd.add_argument('media', nargs='+', help='local media paths in timeline order')
            cmd.add_argument('-o', '--out', required=True, help='new .fcproj path; will not overwrite')
            cmd.add_argument('--name', help='sequence name; defaults to the output stem')
        if name == 'template':
            cmd.add_argument('--narrated', action='store_true', help='include sample speech')
            cmd.add_argument('--format', choices=('film', 'json'), default='json', help='template format')
    if argv and (argv[0] == '-' or Path(argv[0]).suffix.lower() in ('.film', '.json')):
        argv.insert(0, 'render')
    args = parser.parse_args(argv)
    try:
        if args.action == 'doctor':
            return doctor()
        if args.action == 'filmcraft-status':
            status = filmcraft_backend.status()
            print_json(status)
            return 0 if status['ready'] else 1
        if args.action == 'filmcraft-project':
            print_json(filmcraft_backend.create_project(args.media, args.out, name=args.name))
            return 0
        if args.action == 'effects':
            print_json(catalog_json())
            return 0
        if args.action == 'guide':
            sys.stdout.write((HERE / 'docs' / 'DSL.md').read_text(encoding='utf-8'))
            return 0
        if args.action == 'template':
            example = 'narrated' if args.narrated else 'quickstart'
            sys.stdout.write((HERE / 'templates' / f'{example}.{args.format}').read_text(encoding='utf-8'))
            return 0
        if args.action == 'mcp':
            from vidterminal_core.agent_mcp import serve
            return serve(compile_film, inspect_film, render_film, catalog_json, HERE)
        base = film = None
        if args.action == 'make':
            scene = {'title': args.title, 'bg': args.bg, 'duration': args.duration}
            speech = args.say_file.read_text(encoding='utf-8') if args.say_file else args.say
            if speech is not None:
                scene['narration'] = {'text': speech, 'voice': args.voice}
            spec = {'lang': args.lang, 'scenes': [scene]}
            if args.captions or args.srt:
                spec['captions'] = {'auto': True, 'mode': args.captions or 'soft'}
        else:
            if args.spec == '-':
                text, name = sys.stdin.read(), '<stdin>'
            else:
                path = Path(args.spec).absolute()
                if args.action == 'render' and any(Path(dest).resolve() == path.resolve()
                                                   for dest in (args.out, args.srt) if dest):
                    fail('output', 'cannot overwrite the storyboard')
                text, name, base = path.read_text(encoding='utf-8-sig'), str(path), path.parent
            if input_format(name, text, args.format) == 'film':
                film = parse_film(text, name)
                spec = film.spec
            else:
                spec = json.loads(text.removeprefix('\ufeff'))
        try:
            if args.action == 'inspect':
                print_json(inspect_project(spec, base))
                return 0
            if args.action in ('check', 'compile'):
                model = validate(spec, base)
                if args.action == 'compile':
                    print_json(spec)
                else:
                    print_json({'ok': True, 'scenes': len(model['scenes']),
                                'needs_narration': any(s['narration'] for s in model['scenes'])})
                return 0
            out = render(spec, args.out, args.workdir, args.verbose, args.json, base_dir=base,
                         export_size=args.export_size, srt=args.srt, jobs=args.jobs)
        except ValueError as exc:
            if film:
                raise film.error(str(exc)) from None
            raise
        if args.json:
            result = {'ok': True, 'output': out}
            if args.srt:
                result['srt'] = args.srt
            print_json(result)
        return 0
    except (ValueError, OSError, RuntimeError, RecursionError) as exc:
        if getattr(args, 'json', False) or args.action in ('check', 'inspect'):
            print_json({'ok': False, 'error': str(exc)})
        else:
            print(f'vidterminal: {exc}', file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print('vidterminal: interrupted', file=sys.stderr)
        return 130


if __name__ == '__main__':
    sys.exit(main())
