"""Compile the line-oriented .film storyboard language to a Vidterminal spec."""
from __future__ import annotations

import re
import shlex

NUM = re.compile(r'[+-]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?', re.ASCII)
GLOBAL = {'canvas', 'fps', 'export', 'lang', 'font', 'music', 'music-fx', 'captions', 'subtitle'}


def numeric(text):
    if not NUM.fullmatch(text):
        raise ValueError(f'expected a number, got {text!r}')
    return float(text)


def seconds(text):
    if text.endswith('ms'):
        return numeric(text[:-2]) / 1000
    return numeric(text.removesuffix('s'))


def integer(text):
    if not re.fullmatch(r'[0-9]{1,9}', text):
        raise ValueError(f'expected a positive integer, got {text!r}')
    return int(text)


def boolean(text):
    if text not in ('true', 'false'):
        raise ValueError('expected true or false')
    return text == 'true'


def args_in(args, lo, hi, syntax):
    if not lo <= len(args) <= hi:
        raise ValueError(f'usage: {syntax}')


def options(args, types=None):
    result = {}
    for arg in args:
        name, sep, value = arg.partition('=')
        if not sep or not re.fullmatch(r'[a-z][a-z0-9_]*', name):
            raise ValueError(f'expected key=value, got {arg!r}')
        if types is not None and name not in types:
            raise ValueError(f'unknown option {name!r}; try {", ".join(types)}')
        if name in result:
            raise ValueError(f'duplicate option {name!r}')
        if types is None:
            result[name] = seconds(value) if name in ('start', 'duration') else numeric(value) if NUM.fullmatch(value) else value
        else:
            result[name] = types[name](value)
    return result


def effect(args, command):
    if not args:
        raise ValueError(f'usage: {command} NAME [PARAM=VALUE ...]')
    return {'name': args[0], 'params': options(args[1:])}


class Film:
    def __init__(self, source):
        self.source = source
        self.spec = {'scenes': []}
        self.scene = None
        self.prefix = ''
        self.lines = {}
        self.line = 1

    def mark(self, path):
        self.lines[path] = self.line

    def put(self, target, key, value, path=None):
        if key in target:
            raise ValueError(f'{key} is already set')
        target[key] = value
        self.mark(path or key)

    def add(self, target, key, value, path):
        items = target.setdefault(key, [])
        self.mark(f'{path}[{len(items)}]')
        items.append(value)

    def error(self, message):
        path, _, _ = str(message).partition(': ')
        matches = [key for key in self.lines if path == key or path.startswith((key + '.', key + '['))]
        line = self.lines[max(matches, key=len)] if matches else self.line
        return ValueError(f'{self.source}:{line}: {message}')

    def global_command(self, cmd, args):
        if self.scene is not None:
            raise ValueError(f'{cmd} must appear before the first scene')
        if cmd == 'canvas':
            args_in(args, 1, 1, 'canvas WIDTHxHEIGHT')
            match = re.fullmatch(r'([0-9]{1,4})x([0-9]{1,4})', args[0])
            if not match:
                raise ValueError('usage: canvas WIDTHxHEIGHT')
            self.put(self.spec, 'width', int(match[1]))
            self.put(self.spec, 'height', int(match[2]))
            self.mark('width/height')
        elif cmd in ('fps', 'export', 'lang', 'font'):
            args_in(args, 1, 1, f'{cmd} VALUE')
            self.put(self.spec, 'export_size' if cmd == 'export' else cmd,
                     integer(args[0]) if cmd == 'fps' else args[0])
        elif cmd == 'music':
            args_in(args, 1, 2, 'music PATH [volume=0.18]')
            audio = self.spec.setdefault('audio', {})
            self.put(audio, 'music', args[0], 'audio.music')
            for k, v in options(args[1:], {'volume': numeric}).items():
                self.put(audio, k, v, f'audio.{k}')
        elif cmd == 'music-fx':
            self.add(self.spec.setdefault('audio', {}), 'effects', effect(args, cmd), 'audio.effects')
        elif cmd == 'subtitle':
            args_in(args, 1, 1, 'subtitle PATH.srt')
            self.put(self.spec.setdefault('captions', {}), 'file', args[0], 'captions.file')
        elif cmd == 'captions':
            if not args:
                raise ValueError('usage: captions MODE [auto=true lang=eng size=22 margin=18]')
            settings = self.spec.setdefault('captions', {})
            self.put(settings, 'mode', 'soft' if args[0] == 'auto' else args[0], 'captions.mode')
            opts = options(args[1:], {'auto': boolean, 'lang': str, 'size': integer, 'margin': integer})
            if args[0] == 'auto':
                opts.setdefault('auto', True)
            for key, value in opts.items():
                self.put(settings, key, value, f'captions.{key}')

    def command(self, cmd, args):
        if cmd in GLOBAL:
            self.global_command(cmd, args)
            return
        if cmd == 'scene':
            args_in(args, 0, 2, 'scene ["Title"] [DURATION]')
            self.prefix = f'scenes[{len(self.spec["scenes"])}]'
            self.mark(self.prefix)
            self.scene = {}
            self.spec['scenes'].append(self.scene)
            if args and args[0]:
                self.scene['title'] = args[0]
            if len(args) == 2:
                self.scene['duration'] = seconds(args[1])
            return
        if cmd not in ('duration', 'bg', 'gradient', 'image', 'video', 'text', 'say', 'effect', 'voice-fx',
                       'transition', 'caption', 'overlay', 'overlay-video', 'overlay-fx', 'sound', 'sound-fx', 'chapter'):
            raise ValueError(f'unknown command {cmd!r}')
        if self.scene is None:
            raise ValueError(f'{cmd} needs a scene first')
        scene, p = self.scene, self.prefix
        if cmd == 'video':
            args_in(args, 1, 6, 'video PATH [in=TIME out=TIME speed=1 audio=false volume=1]')
            value = {'type': cmd, 'path': args[0], **options(args[1:], {
                'in': seconds, 'out': seconds, 'speed': numeric, 'audio': boolean, 'volume': numeric})}
            self.put(scene, 'bg', value, p + '.bg')
        elif cmd in ('bg', 'gradient', 'image'):
            args_in(args, 2 if cmd == 'gradient' else 1, 2 if cmd == 'gradient' else 1,
                    f'{cmd} ' + ('FROM TO' if cmd == 'gradient' else 'COLOR' if cmd == 'bg' else 'PATH'))
            value = (args[0] if cmd == 'bg' else {'type': cmd, 'from': args[0], 'to': args[1]} if cmd == 'gradient'
                     else {'type': cmd, 'path': args[0]})
            self.put(scene, 'bg', value, p + '.bg')
        elif cmd == 'duration':
            args_in(args, 1, 1, 'duration SECONDS')
            self.put(scene, 'duration', seconds(args[0]), p + '.duration')
        elif cmd == 'text':
            if not args:
                raise ValueError('usage: text "Content" [size=48 color=#ffffff x=0.1 y=0.2 bold=true]')
            self.add(scene, 'texts', {'text': args[0], **options(args[1:], {
                'size': integer, 'color': str, 'x': numeric, 'y': numeric, 'bold': boolean,
                'start': seconds, 'end': seconds, 'box': str})}, p + '.texts')
        elif cmd == 'say':
            if not args:
                raise ValueError('usage: say "Narration" [lang=en voice=F2 ...]')
            self.put(scene, 'narration', {'text': args[0], **options(args[1:], {
                'lang': str, 'voice': str, 'speed': numeric, 'volume': numeric,
                'pad_before': seconds, 'pad_after': seconds})}, p + '.narration')
        elif cmd == 'effect':
            self.add(scene, 'effects', effect(args, cmd), p + '.effects')
        elif cmd == 'voice-fx':
            if 'narration' not in scene:
                raise ValueError('voice-fx needs a say command first')
            self.add(scene['narration'], 'effects', effect(args, cmd), p + '.narration.effects')
        elif cmd == 'caption':
            args_in(args, 3, 3, 'caption START END "Text"')
            self.add(scene, 'captions', dict(start=seconds(args[0]), end=seconds(args[1]), text=args[2]), p + '.captions')
        elif cmd == 'chapter':
            args_in(args, 1, 1, 'chapter "Name"')
            self.put(scene, 'chapter', args[0], p + '.chapter')
        elif cmd in ('overlay', 'overlay-video', 'sound'):
            if not args:
                raise ValueError(f'usage: {cmd} PATH [KEY=VALUE ...]')
            item = {'path': args[0]}
            key = 'sounds' if cmd == 'sound' else 'overlays'
            layer_types = ({'x': numeric, 'y': numeric, 'x_to': numeric, 'y_to': numeric,
                            'width': numeric, 'opacity': numeric, 'start': seconds, 'end': seconds}
                           if key == 'overlays' else {'at': seconds, 'in': seconds, 'out': seconds, 'volume': numeric})
            if cmd == 'overlay-video':
                item['type'] = 'video'
            self.add(scene, key, item | options(args[1:], layer_types), f'{p}.{key}')
        elif cmd in ('sound-fx', 'overlay-fx'):
            key = 'sounds' if cmd == 'sound-fx' else 'overlays'
            if not scene.get(key):
                raise ValueError(f'{cmd} needs a {"sound" if cmd == "sound-fx" else "overlay"} command first')
            self.add(scene[key][-1], 'effects', effect(args, cmd), f'{p}.{key}[{len(scene[key]) - 1}].effects')
        else:
            args_in(args, 1, 2, 'transition NAME [DURATION]')
            value = {'type': args[0]}
            if len(args) == 2:
                if args[0] == 'cut':
                    raise ValueError('a cut has no overlap duration')
                value['duration'] = seconds(args[1])
            self.put(scene, 'transition', value, p + '.transition')


def parse_film(text, source='<film>'):
    """Return a Film with a JSON-compatible spec and source locations."""
    film = Film(source)
    if not isinstance(text, str) or len(text) > 2_000_000:
        raise film.error('expected a storyboard of up to 2 million characters')
    for line, text_line in enumerate(text.removeprefix('\ufeff').split('\n'), 1):
        text_line = text_line.strip()
        if not text_line or text_line.startswith('#'):
            continue
        film.line = line
        try:
            cmd, *args = shlex.split(text_line)
            film.command(cmd, args)
        except ValueError as exc:
            raise film.error(str(exc)) from None
    film.line = 1
    return film
