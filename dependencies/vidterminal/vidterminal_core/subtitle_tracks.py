"""Subtitle import, approximate narration cues, and deterministic SRT export."""
from collections import defaultdict
from heapq import nsmallest
from html import escape, unescape
import re

STAMP = r'(\d{2,6}):(\d{2}):(\d{2})[,.](\d{3})'
TIMING = re.compile(rf'^{STAMP}\s+-->\s+{STAMP}(?:\s+.*)?$')


def clock(parts):
    hours, minutes, seconds, millis = map(int, parts)
    if minutes >= 60 or seconds >= 60:
        raise ValueError('invalid subtitle timestamp')
    return hours * 3600 + minutes * 60 + seconds + millis / 1000


def read_srt(path):
    try:
        with path.open(encoding='utf-8-sig') as file:
            data = file.read(2_000_001)
    except (OSError, ValueError) as exc:
        raise ValueError(f'captions.file: {exc}') from None
    blocks = re.split(r'\n(?:[ \t]*\n)+', data.strip()) if data.strip() else []
    if len(data) > 2_000_000 or len(blocks) > 4096:
        raise ValueError('captions.file: SRT must contain at most 4096 cues and 2 million characters')
    cues = []
    for i, block in enumerate(blocks, 1):
        lines = block.splitlines()
        if lines and lines[0].strip().isdigit():
            lines.pop(0)
        try:
            match = TIMING.fullmatch(lines[0].strip()) if lines else None
            if not match or len(lines) < 2:
                raise ValueError('expected a time range and cue text')
            start, end = clock(match.groups()[:4]), clock(match.groups()[4:])
            if end <= start:
                raise ValueError('end time must follow start time')
            text = unescape(re.sub(r'</?(?:i|b|u|font)(?:\s+[^>]*)?>', '', '\n'.join(lines[1:]), flags=re.I))
            if not text.strip() or len(text) > 8192 or '\0' in text:
                raise ValueError('caption text must have 1–8192 characters')
            cues.append((start, end, text))
        except ValueError as exc:
            raise ValueError(f'captions.file: cue {i}: {exc}') from None
    return cues


def speech_cues(text, start, length):
    words = text.split()
    if not words or length <= 0:
        return []
    chunks = []
    line = []
    chars = 0
    for word in words:
        if line and chars + len(word) > 72:
            chunks.append(' '.join(line))
            line, chars = [], 0
        line.append(word)
        chars += len(word) + 1
        if chars >= 26 and word.endswith(('.', '!', '?', '。', '！', '？', '।')):
            chunks.append(' '.join(line))
            line, chars = [], 0
    if line:
        chunks.append(' '.join(line))
    while len(chunks) > max(1, int(length * 2)):
        chunks = [' '.join(chunks[i:i + 2]) for i in range(0, len(chunks), 2)]
    total = sum(len(chunk) for chunk in chunks)
    cursor, cues = 0, []
    for chunk in chunks:
        left = start + length * cursor / total
        cursor += len(chunk)
        cues.append((left, start + length * cursor / total, chunk))
    return cues


def timestamp(ms):
    whole, millis = divmod(ms, 1000)
    minutes, seconds = divmod(whole, 60)
    hours, minutes = divmod(minutes, 60)
    return f'{hours:02d}:{minutes:02d}:{seconds:02d},{millis:03d}'


def make_srt(cues, length):
    changes = defaultdict(list)
    texts = {}
    for i, (start, end, text) in enumerate(cues):
        start, end = round(max(0, start) * 1000), round(min(end, length) * 1000)
        lines = [line.strip() for line in text.splitlines() if line.strip()]
        if start >= end or not lines:
            continue
        texts[i] = '\n'.join(escape(line, quote=False) for line in lines)
        changes[start].append((i, True))
        changes[end].append((i, False))
    active, combined = set(), []
    before = 0
    for when in sorted(changes):
        if active and before < when:
            text = '\n'.join(dict.fromkeys(texts[i] for i in nsmallest(4, active)))
            if combined and combined[-1][1:] == (before, text):
                combined[-1] = (combined[-1][0], when, text)
            else:
                combined.append((before, when, text))
        for i, enters in changes[when]:
            (active.add if enters else active.discard)(i)
        before = when
    return '\n'.join(f'{i}\n{timestamp(start)} --> {timestamp(end)}\n{text}\n'
                     for i, (start, end, text) in enumerate(combined, 1))
