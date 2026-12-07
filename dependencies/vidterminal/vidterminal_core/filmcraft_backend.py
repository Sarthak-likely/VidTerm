"""Optional FilmCraft desktop, CLI, and MCP engine entry points."""
from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent


def executable(name, env_key):
    override = os.environ.get(env_key)
    if override is not None:
        requested = shutil.which(os.path.expanduser(override))
        if not requested:
            raise RuntimeError(f'{env_key} is set but not executable: {override}')
        return Path(requested).absolute()
    bundle = ROOT / 'engines' / 'filmcraft'
    checkout = Path.home() / 'filmcraft' / 'target'
    for directory in (bundle / 'usr' / 'bin', bundle / 'bin', bundle, checkout / 'release', checkout / 'debug'):
        path = directory / name
        if path.is_file() and os.access(path, os.X_OK):
            return path
    installed = shutil.which(name)
    return Path(installed).absolute() if installed else None


def resolve(*, desktop=False):
    return executable('filmcraft', 'FILMCRAFT_GUI') if desktop else executable('filmcraft-cli', 'FILMCRAFT_CLI')


def require(*, desktop=False):
    path = resolve(desktop=desktop)
    if path is None:
        which = 'desktop' if desktop else 'CLI'
        raise RuntimeError(f'FilmCraft {which} not found. See FILMCRAFT.md for installation and overrides.')
    return path


def launch(args, *, desktop=False):
    """Forward the process unchanged, including its stdio and exit code."""
    binary = require(desktop=desktop)
    os.execv(binary, [str(binary), *args])


def run_filmcraft(args, **kwargs):
    """Run FilmCraft headlessly with subprocess.run options (no shell)."""
    if isinstance(args, (str, bytes)):
        raise TypeError('FilmCraft arguments must be a sequence, not a shell command')
    return subprocess.run([str(require()), *args], **kwargs)


def result_json(args, action):
    result = run_filmcraft(args, capture_output=True, text=True, encoding='utf-8', errors='replace', timeout=120)
    if result.returncode:
        detail = (result.stderr.strip() or result.stdout.strip())[-2000:]
        raise RuntimeError(f'FilmCraft {action} failed (exit {result.returncode}): {detail}')
    try:
        data = json.loads(result.stdout)
    except ValueError as exc:
        raise RuntimeError(f'FilmCraft {action} did not return JSON: {exc}') from None
    if not isinstance(data, dict):
        raise RuntimeError(f'FilmCraft {action} did not return an object')
    return data


def create_project(media, output, *, name=None):
    """Import ordered local media and build an editable native project without clobbering output."""
    target = Path(output).absolute()
    if target.suffix.lower() != '.fcproj':
        raise ValueError('FilmCraft project output must end in .fcproj')
    if target.exists() or target.is_symlink():
        raise ValueError(f'FilmCraft project already exists: {target}')
    paths = [Path(path).resolve() for path in media]
    if not 1 <= len(paths) <= 128 or any(not path.is_file() for path in paths):
        raise ValueError('Provide 1–128 existing local media files')
    if len(set(paths)) != len(paths):
        raise ValueError('Provide each media file once; repeat clips using FilmCraft timeline commands')
    if name is not None and (not name.strip() or len(name) > 240 or '\0' in name):
        raise ValueError('FilmCraft sequence name must have 1–240 characters')
    require()
    target.parent.mkdir(parents=True, exist_ok=True)
    stages = []
    try:
        for _ in range(2):
            fd, stage = tempfile.mkstemp(prefix='.vidterminal-', suffix='.fcproj', dir=target.parent)
            stages.append(Path(stage))
            os.close(fd)
        imported = result_json(['--compact', '--save-as', str(stages[0]), 'import', *map(str, paths)], 'import')
        items = imported.get('items')
        errors = imported.get('errors')
        if (errors or imported.get('sequences') or not isinstance(items, list) or len(items) != len(paths)
                or any(type(item) is not int or item < 1 for item in items)):
            raise RuntimeError('FilmCraft could not import all inputs as media clips: ' + str(errors or imported)[-1500:])
        params = json.dumps({'name': name or target.stem, 'fromItems': items}, ensure_ascii=False)
        edited = result_json(['--compact', '--project', str(stages[0]), '--save-as', str(stages[1]),
                              'exec', 'file.newSequence', params], 'sequence creation')
        if type(edited.get('sequence')) is not int or not stages[1].stat().st_size:
            raise RuntimeError('FilmCraft did not save the requested sequence')
        os.link(stages[1], target)
        return {'ok': True, 'output': str(target), 'items': items, 'sequence': edited['sequence']}
    except subprocess.TimeoutExpired as exc:
        raise RuntimeError(f'FilmCraft project creation timed out ({exc.timeout}s)') from None
    finally:
        for stage in stages:
            stage.unlink(missing_ok=True)


def status():
    result = {}
    for key, desktop in (('cli', False), ('desktop', True)):
        try:
            path = resolve(desktop=desktop)
        except (OSError, RuntimeError) as exc:
            result[key] = {'path': None, 'error': str(exc)}
        else:
            result[key] = {'path': str(path) if path else None}
    if path := result['cli']['path']:
        try:
            version = subprocess.run([path, '--version'], text=True, capture_output=True, timeout=10, check=True)
            result['cli']['version'] = version.stdout.strip()
        except subprocess.CalledProcessError as exc:
            result['cli']['error'] = (exc.stderr.strip() or f'exit {exc.returncode}')[-2000:]
        except (OSError, subprocess.TimeoutExpired) as exc:
            result['cli']['error'] = str(exc)
    result['ready'] = bool(result['cli'].get('version'))
    return result
