"""Small MCP stdio adapter over the same Vidterminal compiler and renderer."""
from __future__ import annotations

import json
import sys
from pathlib import Path

VERSIONS = ('2025-11-25', '2025-06-18', '2025-03-26', '2024-11-05')
MAX_MESSAGE = 16 * 1024 * 1024
SCRIPT = {'type': 'string', 'description': 'Complete Vidterminal .film source', 'maxLength': 2_000_000}
BASE_DIR = {'type': 'string', 'description': 'Directory used for relative asset and output paths; use an absolute path',
            'minLength': 1, 'maxLength': 4096}


def tool(name, description, properties, required):
    return dict(name='vidterminal_' + name, description=description,
                inputSchema=dict(type='object', properties=properties, required=required, additionalProperties=False))


TOOLS = {
    t['name']: t for t in (
        tool('guide', 'Get concise .film syntax, example scripts, and discoverable effect names.', {}, []),
        tool('check', 'Check .film syntax, local assets, and timeline settings without rendering.',
             {'script': SCRIPT, 'base_dir': BASE_DIR}, ['script']),
        tool('inspect', 'Report .film scene frame ranges, layers and unknown narration lengths without rendering.',
             {'script': SCRIPT, 'base_dir': BASE_DIR}, ['script']),
        tool('render', 'Render a .film storyboard to an MP4 on the local filesystem. May replace the named output.',
             {'script': SCRIPT, 'base_dir': BASE_DIR, 'output': {
                 'type': 'string', 'minLength': 1, 'maxLength': 4096,
                 'description': 'Requested .mp4 path; use an absolute path or set base_dir'}, 'srt': {
                 'type': 'string', 'minLength': 1, 'maxLength': 4096,
                 'description': 'Optional .srt sidecar path, relative to base_dir or absolute'}}, ['script', 'output']),
    )
}


def validate_arguments(name, args):
    schema = TOOLS[name]['inputSchema']
    if not isinstance(args, dict):
        raise ValueError('arguments must be an object')
    for key in schema['required']:
        if key not in args:
            raise ValueError(f'missing argument: {key}')
    for key, value in args.items():
        rules = schema['properties'].get(key)
        if rules is None:
            raise ValueError(f'unknown argument: {key}')
        if not isinstance(value, str) or not rules.get('minLength', 0) <= len(value) <= rules['maxLength'] or '\0' in value:
            raise ValueError(f'invalid string argument: {key}')


def serve(compile_film, inspect_film, render_film, catalog_json, here):
    def send(response):
        sys.stdout.write(json.dumps(response, ensure_ascii=True) + '\n')
        sys.stdout.flush()

    def call_tool(name, args):
        validate_arguments(name, args)
        if name == 'vidterminal_guide':
            return {'ok': True, 'syntax': (here / 'docs' / 'DSL.md').read_text(encoding='utf-8'), 'effects': catalog_json()}
        base = Path(args.get('base_dir', '.')).resolve()
        if not base.is_dir():
            raise ValueError(f'base_dir is not a directory: {base}')
        if name == 'vidterminal_check':
            compiled = compile_film(args['script'], base_dir=base)
            return {'ok': True, 'scenes': len(compiled['scenes']),
                    'needs_narration': any('narration' in scene for scene in compiled['scenes'])}
        if name == 'vidterminal_inspect':
            return inspect_film(args['script'], base_dir=base)
        output = (base / args['output']).absolute()
        sidecar = (base / args['srt']).absolute() if 'srt' in args else None
        payload = {'ok': True, 'output': render_film(args['script'], output, base_dir=base, quiet=True, srt=sidecar)}
        if sidecar:
            payload['srt'] = str(sidecar)
        return payload

    initialized = False
    stream = sys.stdin.buffer
    while line := stream.readline(MAX_MESSAGE + 1):
        reply = {'jsonrpc': '2.0', 'id': None}
        if len(line) > MAX_MESSAGE:
            while line and not line.endswith(b'\n'):
                line = stream.readline(MAX_MESSAGE + 1)
            send(reply | {'error': {'code': -32700, 'message': 'Message too large'}})
            continue
        try:
            request = json.loads(line)
        except (ValueError, RecursionError):
            send(reply | {'error': {'code': -32700, 'message': 'Parse error'}})
            continue
        if (not isinstance(request, dict) or request.get('jsonrpc') != '2.0'
                or not isinstance(request.get('method'), str)
                or ('id' in request and type(request['id']) not in (int, str))):
            send(reply | {'error': {'code': -32600, 'message': 'Invalid request'}})
            continue
        if 'id' not in request:
            continue
        reply['id'] = request['id']
        method, params = request['method'], request.get('params', {})
        code, error = -32602, None
        if not isinstance(params, dict):
            error = 'Expected object parameters'
        elif method == 'initialize':
            version = params.get('protocolVersion')
            if not isinstance(version, str):
                error = 'Expected protocolVersion'
            else:
                initialized = True
                result = {'protocolVersion': version if version in VERSIONS else VERSIONS[0],
                          'capabilities': {'tools': {}}, 'serverInfo': {'name': 'vidterminal', 'version': '1.0.0'},
                          'instructions': 'Write a .film storyboard, check it, then render it to a local MP4.'}
        elif method == 'ping':
            result = {}
        elif not initialized:
            code, error = -32002, 'Server not initialized'
        elif method == 'tools/list':
            result = {'tools': list(TOOLS.values())}
        elif method == 'tools/call':
            name = params.get('name')
            if not isinstance(name, str) or name not in TOOLS:
                error = 'Unknown tool'
            else:
                try:
                    payload = call_tool(name, params.get('arguments', {}))
                except (ValueError, OSError, RuntimeError, RecursionError) as exc:
                    payload = {'ok': False, 'error': str(exc)}
                result = {'content': [{'type': 'text', 'text': json.dumps(payload, ensure_ascii=False)}],
                          'isError': not payload['ok']}
        else:
            code, error = -32601, 'Method not found'
        send(reply | ({'error': {'code': code, 'message': error}} if error else {'result': result}))
    return 0
