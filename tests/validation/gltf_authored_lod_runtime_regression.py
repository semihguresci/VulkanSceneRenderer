"""Exercise authored node and material tiers, live raster switching, and Save As."""

import argparse
import base64
import json
import os
from pathlib import Path
import struct
import subprocess

import numpy as np
from PIL import Image

from gltf_accessor_runtime_regression import load_asset
from gltf_extended_materials_runtime_regression import validation_log_error


WIDTH, HEIGHT = 640, 360
EXTENSION = 'MSFT_lod'
THRESHOLDS = [.20, .045, .004]
LEFT_X = -1.15
SAVED_HEIGHT = 1.4
SAMPLES = {6: (0, 'deferred-raster'), 17: (1, 'deferred-raster'),
           29: (2, 'deferred-raster'), 38: (2, 'deferred-raster'),
           48: (2, 'forward-raster'), 52: (2, 'forward-raster'), 55: (1, 'forward-raster'),
           64: (0, 'forward-raster')}


def write_fixture(path):
    document = {
        'asset': {'version': '2.0'}, 'scene': 0,
        'scenes': [{'nodes': [0, 3]}],
        'extensionsUsed': [EXTENSION, 'KHR_materials_unlit'],
        'extensionsRequired': [EXTENSION],
        'nodes': [], 'meshes': [], 'materials': [],
        'accessors': [], 'bufferViews': [],
    }
    payload = bytearray()

    def accessor(data, component_type, count, kind, bounds=None):
        payload.extend(b'\0' * (-len(payload) % 4))
        view = {'buffer': 0, 'byteOffset': len(payload), 'byteLength': len(data)}
        document['bufferViews'].append(view)
        payload.extend(data)
        entry = {'bufferView': len(document['bufferViews']) - 1,
                 'componentType': component_type, 'count': count, 'type': kind}
        if bounds:
            entry['min'], entry['max'] = bounds
        document['accessors'].append(entry)
        return len(document['accessors']) - 1

    def mesh(name, vertices, parts, material):
        positions = accessor(struct.pack(f'<{len(vertices) * 3}f',
                               *(coordinate for vertex in vertices for coordinate in vertex)),
                             5126, len(vertices), 'VEC3',
                             [[fn(vertex[i] for vertex in vertices) for i in range(3)]
                              for fn in (min, max)])
        primitives = []
        for indices in parts:
            index = accessor(struct.pack(f'<{len(indices)}H', *indices),
                             5123, len(indices), 'SCALAR')
            primitives.append({'attributes': {'POSITION': positions}, 'indices': index,
                               'material': material})
        document['meshes'].append({'name': name, 'primitives': primitives})

    for name, color in [
        ('Red geometry', [1, .015, .015]), ('Green geometry', [.015, .8, .015]),
        ('Blue geometry', [.015, .02, 1]), ('Orange shading', [1, .25, .01]),
        ('Violet shading', [.55, .015, .8]), ('Cyan shading', [.015, .65, .8]),
    ]:
        document['materials'].append({'name': name, 'doubleSided': True,
            'pbrMetallicRoughness': {'baseColorFactor': [*color, 1]},
            'extensions': {'KHR_materials_unlit': {}}})
    document['materials'][3]['extensions'][EXTENSION] = {'ids': [4, 5]}
    document['materials'][3]['extras'] = {'MSFT_screencoverage': THRESHOLDS}

    square = [(-.8, -.8, 0), (.8, -.8, 0), (.8, .8, 0), (-.8, .8, 0)]
    mesh('Square fan', [*square, (0, 0, 0)], ((0, 1, 4, 1, 2, 4, 2, 3, 4, 3, 0, 4),), 0)
    mesh('Split diamond', [(0, -.8, 0), (.8, 0, 0), (0, .8, 0), (-.8, 0, 0)],
         ((0, 1, 2), (0, 2, 3)), 1)
    mesh('Triangle', [(-.8, -.6, 0), (.8, -.6, 0), (0, .8, 0)], ((0, 1, 2),), 2)
    mesh('Fixed topology', square, ((0, 1, 2, 0, 2, 3),), 3)
    for index, name in enumerate(('Geometry LOD', 'Geometry middle',
                                  'Geometry coarse', 'Material LOD')):
        document['nodes'].append({'mesh': index, 'name': name,
                                  'translation': [LEFT_X if index < 3 else -LEFT_X, 0, 0]})
    document['nodes'][0]['extensions'] = {EXTENSION: {'ids': [1, 2]}}
    document['nodes'][0]['extras'] = {'MSFT_screencoverage': THRESHOLDS}
    encoded = base64.b64encode(payload).decode('ascii')
    document['buffers'] = [{'byteLength': len(payload),
                            'uri': 'data:application/octet-stream;base64,' + encoded}]
    path.write_text(json.dumps(document), encoding='utf-8')


def write_sequence(path, editing=True):
    cameras = []
    for frame, distance, offset in [(1, 4, 0), (6, 4, 0), (17, 9, 0),
                                     (29, 17, 0), (38, 17, 35), (44, 17, 0),
                                     (52, 17, 0), (55, 9, 0), (64, 4, 0)]:
        cameras.append({'frame': frame, 'position': [offset, 0, distance],
                        'target': [offset, 0, 0]})
    events = [{'frame': 45, 'technique': 'forward-raster'}]
    if editing:
        for frame, height in ((49, 1.8), (53, 0), (61, SAVED_HEIGHT)):
            events.append({'frame': frame, 'nodeTransform': {
                'node': {'sourceNode': 0},
                'matrix': [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, LEFT_X, height, 0, 1]}})
    focal = (HEIGHT / 2) * (1 + 2**.5)
    distances = {6: 4, 17: 9, 29: 17, 48: 17, 52: 17, 55: 9, 64: 4}
    for frame, distance in distances.items():
        height = SAVED_HEIGHT if not editing or frame == 64 else (1.8 if frame == 52 else 0)
        events.append({'frame': frame, 'depthProbe': [round(WIDTH / 2 + LEFT_X * focal / distance),
                                                        round(HEIGHT / 2 - height * focal / distance)]})
    path.write_text(json.dumps({'schemaVersion': 1, 'frames': 64,
        'camera': cameras, 'sampleFrames': list(SAMPLES),
        'events': sorted(events, key=lambda event: event['frame'])}), encoding='utf-8')


def check_colors(path, tier):
    with Image.open(path) as image:
        pixels = np.asarray(image.convert('RGB'), dtype=np.float32)
    left = pixels[:, :WIDTH // 2]
    right = pixels[:, WIDTH // 2:]
    primary = (left[..., tier] > 95) & (left[..., tier] > np.max(
        left[..., [index for index in range(3) if index != tier]], axis=-1) * 1.6)
    red, green, blue = right.transpose(2, 0, 1)
    secondary = ((red > 95) & (green > blue * 1.7),
                 (red > 95) & (blue > 95) & (green < np.minimum(red, blue) * .65),
                 (green > 95) & (blue > 95) & (red < np.minimum(green, blue) * .65))[tier]
    assert np.count_nonzero(primary) > 45, f'Geometry tier {tier} did not render in {path}'
    assert np.count_nonzero(secondary) > 45, f'Material tier {tier} did not render in {path}'


def check_run(output, label):
    identity = None
    for frame, (tier, technique) in SAMPLES.items():
        name = label if frame == 64 else f'{label}.frame-{frame:04}'
        state = json.loads((output / f'{name}.telemetry.json').read_text(encoding='utf-8-sig'))
        assert state['technique'] == technique, (frame, state['technique'])
        rows = state['geometryLod']['authored']
        node = next(item for item in rows if item['kind'] == 'node' and item['name'] == 'Geometry LOD')
        material = next(item for item in rows if item.get('material') == 'Orange shading')
        assert (node['tier'], material['tier']) == (tier, tier), (frame, rows)
        if frame == 38:
            assert node['offscreen'] and material['offscreen'], (frame, rows)
            continue
        assert not node['offscreen'] and not material['offscreen'], (frame, rows)
        check_colors(output / f'{name}.png', tier)
        draws = state['geometryLod']['primary']['triangles']
        assert draws == (6, 4, 3)[tier], (frame, draws)
        routes = state['depthProbe']['sceneInteraction']
        for method in ('cpu', 'gpu'):
            assert routes[method]['selection']['name'] == 'Geometry LOD', (frame, routes)
            selected = routes[method]['selection']['sourceNode']
            if identity is None:
                identity = selected
            assert selected == identity, (frame, routes)


def run_renderer(renderer, output, label, source, sequence, save=None):
    command = [str(renderer), '--hidden', '--no-ui', '--validation', '--width', str(WIDTH),
        '--height', str(HEIGHT), '--render-technique', 'deferred-raster', '--msaa', '1',
        '--no-taa', '--no-ddgi', '--no-ray-query', '--no-bloom', '--display-mode', 'lit',
        '--background-color', '.12', '.12', '.12',
        '--camera-fov', '45', '--capture-sequence', str(sequence),
        '--model', str(source), '--screenshot', str(output / f'{label}.png')]
    if save:
        command.extend(('--save-scene', str(save)))
    log = output / f'{label}.log'
    with log.open('x', encoding='utf-8') as stream:
        result = subprocess.run(command, cwd=renderer.parent, stdout=stream,
            stderr=subprocess.STDOUT, timeout=240,
            creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    assert result.returncode == 0, log
    assert not validation_log_error(log.read_text(encoding='utf-8', errors='replace')), log
    check_run(output, label)


def check_export(path):
    source, _ = load_asset(path)
    for table, owner, expected in [
        ('nodes', 'Geometry LOD', ['Geometry middle', 'Geometry coarse']),
        ('materials', 'Orange shading', ['Violet shading', 'Cyan shading']),
    ]:
        entries = source[table]
        root = next(entry for entry in entries if entry.get('name') == owner)
        ids = root['extensions'][EXTENSION]['ids']
        assert [entries[index]['name'] for index in ids] == expected, (table, ids)
        assert root['extras']['MSFT_screencoverage'] == THRESHOLDS, root


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--renderer', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True)
    fixture, sequence = output / 'authored.gltf', output / 'dolly.json'
    write_fixture(fixture)
    write_sequence(sequence)
    if args.renderer:
        renderer = args.renderer.resolve(strict=True)
        saved = output / 'saved.glb'
        run_renderer(renderer, output, 'authored', fixture, sequence, save=saved)
        check_export(saved)
        reloaded = output / 'reload-dolly.json'
        write_sequence(reloaded, editing=False)
        run_renderer(renderer, output, 'reloaded', saved, reloaded)
        print('Verified authored tiers and stable picking in both raster engines before and after Save As.')


if __name__ == '__main__':
    main()
