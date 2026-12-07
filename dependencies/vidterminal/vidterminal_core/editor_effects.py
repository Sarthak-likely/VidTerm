"""Vidterminal implementations of effects inspired by FilmCraft's effect catalog."""
from dataclasses import dataclass


@dataclass(frozen=True)
class TextParam:
    kind: str
    default: str | None = None
    choices: tuple[str, ...] = ()


CURVES = ('none', 'darker', 'lighter', 'linear_contrast', 'medium_contrast', 'strong_contrast',
          'increase_contrast', 'vintage', 'cross_process', 'negative', 'color_negative')
RGB = {'red': (1, 0, 3), 'green': (1, 0, 3), 'blue': (1, 0, 3)}
KEY = {'color': TextParam('color', '#00ff00'), 'similarity': (.15, .00001, 1), 'blend': (.08, 0, 1)}

FILMCRAFT_VIDEO = {
    'brightness-contrast': ({'brightness': (0, -1, 1), 'contrast': (1, 0, 3)},
                            'eq=brightness={brightness}:contrast={contrast}'),
    'gaussian-blur': ({'sigma': (3, 0, 30)}, 'gblur=sigma={sigma}'),
    'directional-blur': ({'angle': (45, 0, 360), 'radius': (5, 0, 64)}, 'dblur=angle={angle}:radius={radius}'),
    'fast-box-blur': ({'radius': (4, 0, 32), 'passes': (2, 1, 4)},
                      "boxblur=lr='min({radius},min(w,h)/2)':cr='min({radius},min(cw,ch)/2)':lp={passes:.0f}"),
    'unsharp-mask': ({'amount': (.8, 0, 5), 'radius': (2, 1, 6)}, ''),
    'camera-blur': ({'radius': (6, 0, 30)}, 'gblur=sigma={radius}:steps=3'),
    'gamma-correction': ({'gamma': (1.2, .1, 4)}, 'eq=gamma={gamma}'),
    'proc-amp': ({'brightness': (0, -1, 1), 'contrast': (1, 0, 3), 'saturation': (1, 0, 3), 'hue': (0, -360, 360)},
                 'eq=brightness={brightness}:contrast={contrast}:saturation={saturation},hue=h={hue}'),
    'vibrance': ({'intensity': (.3, -2, 2)}, 'vibrance=intensity={intensity}'),
    'color-balance': ({name: (0, -1, 1) for name in ('shadow_r', 'shadow_g', 'shadow_b', 'mid_r', 'mid_g', 'mid_b', 'hi_r', 'hi_g', 'hi_b')},
                      'colorbalance=rs={shadow_r}:gs={shadow_g}:bs={shadow_b}:rm={mid_r}:gm={mid_g}:bm={mid_b}:rh={hi_r}:gh={hi_g}:bh={hi_b}:pl=1'),
    'tint': ({'black': TextParam('color', '#000'), 'white': TextParam('color', '#fff'), 'amount': (1, 0, 1)}, ''),
    'color-pass': (KEY, 'format=rgb24,colorhold=color={color}:similarity={similarity}:blend={blend}'),
    'channel-mix': (RGB, 'colorchannelmixer=rr={red}:gg={green}:bb={blue}'),
    'rgb-curves': ({'preset': TextParam('choice', 'none', CURVES),
                    **{channel: TextParam('curve', '') for channel in ('master', 'red', 'green', 'blue')}}, ''),
    'lut': ({'file': TextParam('cube'), 'interp': TextParam('choice', 'tetrahedral', ('nearest', 'trilinear', 'tetrahedral'))}, ''),
    'levels': ({'black': (0, 0, .49), 'white': (1, .50, 1)},
               'colorlevels=rimin={black}:gimin={black}:bimin={black}:rimax={white}:gimax={white}:bimax={white}'),
    'posterize': ({'levels': (8, 2, 64)}, ''),
    'posterize-time': ({'fps': (8, 1, 60)}, ''),
    'echo': ({'frames': (4, 2, 8)}, 'tmix=frames={frames:.0f}'),
    'find-edges': ({'low': (.08, 0, 1), 'high': (.20, 0, 1)}, 'edgedetect=low={low}:high={high}:mode=wires'),
    'emboss': ({}, "convolution=0m='-2 -1 0 -1 1 1 0 1 2':0bias=128,hue=s=0"),
    'noise': ({'amount': (12, 0, 100), 'seed': (1234, 0, 2147483647)},
              'noise=all_strength={amount:.0f}:all_seed={seed:.0f}:all_flags=t+u'),
    'median': ({'radius': (2, 1, 8)}, 'median=radius={radius:.0f}'),
    'crop': ({name: (.05, 0, .49) for name in ('left', 'right', 'top', 'bottom')}, ''),
    'offset': ({'x': (.05, 0, 1), 'y': (0, 0, 1)}, 'scroll=horizontal=0:vertical=0:hpos={x}:vpos={y}'),
    'lens-distortion': ({'amount': (.12, -1, 1), 'quartic': (0, -1, 1)},
                        'lenscorrection=k1={amount}:k2={quartic}:i=bilinear:fc=black'),
    'grid': ({'spacing': (48, 4, 1024), 'thickness': (1, 1, 16), 'color': TextParam('color', '#fff'),
              'opacity': (.6, 0, 1)}, 'drawgrid=w={spacing:.0f}:h={spacing:.0f}:t={thickness:.0f}:c={color}@{opacity}'),
}

KEYING = {
    'ultra-key': (KEY, 'format=yuva444p,chromakey=color={color}:similarity={similarity}:blend={blend}'),
    'color-key': (KEY, 'format=rgba,colorkey=color={color}:similarity={similarity}:blend={blend}'),
    'luma-key': ({'threshold': (.08, 0, 1), 'tolerance': (.05, 0, 1), 'softness': (.05, 0, 1)},
                 'format=yuva444p,lumakey=threshold={threshold}:tolerance={tolerance}:softness={softness}'),
}

STEREO = 'aformat=channel_layouts=stereo,'
FILMCRAFT_AUDIO = {
    'amplify': ({'db': (3, -60, 20)}, 'volume={db}dB'),
    'de-esser': ({'intensity': (.4, 0, 1), 'max_reduction': (.5, 0, 1), 'frequency': (.5, 0, 1)},
                 'deesser=i={intensity}:m={max_reduction}:f={frequency}'),
    'noise-gate': ({'threshold': (.06, 0, 1), 'ratio': (3, 1, 20), 'attack_ms': (20, .01, 1000), 'release_ms': (250, .01, 2000)},
                   'agate=threshold={threshold}:ratio={ratio}:attack={attack_ms}:release={release_ms}'),
    'single-band-compressor': ({'threshold': (.125, .00097563, 1), 'ratio': (4, 1, 20), 'attack_ms': (15, .01, 1000),
                                'release_ms': (150, .01, 2000), 'makeup': (1, 1, 16)},
                               'acompressor=threshold={threshold}:ratio={ratio}:attack={attack_ms}:release={release_ms}:makeup={makeup}'),
    'hard-limiter': ({'limit': (.85, .0625, 1), 'attack_ms': (5, .1, 80), 'release_ms': (50, 1, 1000)},
                     'alimiter=limit={limit}:attack={attack_ms}:release={release_ms}:level=0:latency=1'),
    'bandpass': ({'freq': (1000, 20, 20000), 'q': (1, .1, 20)}, 'bandpass=f={freq}:t=q:w={q}'),
    'notch-filter': ({'freq': (60, 20, 20000), 'q': (8, .1, 30)}, 'bandreject=f={freq}:t=q:w={q}'),
    'de-hummer': ({'freq': (60, 45, 65), 'q': (14, 2, 30)}, ''),
    'multitap-delay': ({'delay_ms': (100, 10, 300), 'decay': (.4, .01, .8)}, ''),
    'phaser': ({'speed': (.5, .1, 2), 'decay': (.4, 0, .99), 'delay_ms': (3, 0, 5)},
               'aphaser=speed={speed}:decay={decay}:delay={delay_ms}'),
    'automatic-click-remover': ({'strength': (2, 1, 100)}, 'adeclick=t={strength}'),
    'declip': ({'strength': (10, 1, 100)}, 'adeclip=t={strength}'),
    'distortion': ({'bits': (8, 1, 32), 'mix': (.5, 0, 1)}, 'acrusher=bits={bits}:mix={mix}'),
    'vocal-enhancer': ({'amount': (1.5, 0, 8), 'freq': (7500, 2000, 12000)}, 'aexciter=amount={amount}:freq={freq}'),
    'channel-volume': ({'left': (1, 0, 4), 'right': (1, 0, 4)}, STEREO + 'pan=stereo|c0={left}*c0|c1={right}*c1'),
    'balance': ({'position': (0, -1, 1)}, STEREO + 'stereotools=balance_out={position}'),
    'swap-channels': ({}, STEREO + 'pan=stereo|c0=c1|c1=c0'),
    'fill-left-with-right': ({}, STEREO + 'pan=stereo|c0=c1|c1=c1'),
    'fill-right-with-left': ({}, STEREO + 'pan=stereo|c0=c0|c1=c0'),
    'invert': ({}, 'volume=-1'),
    'mute': ({}, 'volume=0'),
}

VIDEO_ALIASES = {'black-white': 'grayscale', 'invert': 'negative', 'horizontal-flip': 'flip-h',
                 'vertical-flip': 'flip-v', 'leave-color': 'color-pass', 'mosaic': 'pixelate',
                 'color-grading': 'grade', 'rgb-split': 'chroma-shift', 'procamp': 'proc-amp'}
AUDIO_ALIASES = {'deesser': 'de-esser', 'parametric-equalizer': 'equalizer', 'de-noise': 'denoise',
                 'denoise': 'denoise', 'chorus-flanger': 'chorus', 'simple-notch-filter': 'notch-filter',
                 'panner': 'balance', 'dehummer': 'de-hummer'}
OVERLAY_SAFE = ('gaussian-blur', 'directional-blur', 'fast-box-blur', 'unsharp-mask', 'lut', 'tint')
