"""Opt-in desktop regression for a local texture larger than 256 MiB.

Requires a 64-bit build, a Vulkan GPU, at least 4 GiB free host memory,
and about 300 MiB temporary disk space. Only the small captures and logs
are retained. The PNG is emitted uncompressed to exercise both input and
output sizes with a single image.
"""
import argparse
import json
from pathlib import Path
import struct
import subprocess
from tempfile import TemporaryDirectory
import zlib


def chunk(stream, kind, data):
    stream.write(struct.pack('>I', len(data)))
    stream.write(kind)
    stream.write(data)
    stream.write(struct.pack('>I', zlib.crc32(data, zlib.crc32(kind))))


def fixture(folder, width, height):
    texture = folder / 'bands.png'
    with texture.open('wb') as stream:
        stream.write(b'\x89PNG\r\n\x1a\n')
        chunk(stream, b'IHDR', struct.pack('>2I5B', width, height, 8, 6, 0, 0, 0))
        encoder = zlib.compressobj(0)
        row = b'\0' + b'\x16\xb2\xc4\xff' * (width // 2) + b'\xe1\x88\x20\xff' * (width - width // 2)
        for _ in range(height):
            data = encoder.compress(row)
            if data:
                chunk(stream, b'IDAT', data)
        chunk(stream, b'IDAT', encoder.flush())
        chunk(stream, b'IEND', b'')
    assert texture.stat().st_size > 256 << 20
    vertices = (-1, -1, 0, 1, -1, 0, 1, 1, 0, -1, -1, 0, 1, 1, 0, -1, 1, 0)
    uv = (0, 1, 1, 1, 1, 0, 0, 1, 1, 0, 0, 0)
    (folder / 'quad.bin').write_bytes(struct.pack('<30f', *vertices, *uv))
    document = {
        'asset': {'version': '2.0'}, 'scene': 0, 'scenes': [{'nodes': [0]}], 'nodes': [{'mesh': 0}],
        'buffers': [{'uri': 'quad.bin', 'byteLength': 120}],
        'bufferViews': [{'buffer': 0, 'byteLength': 72}, {'buffer': 0, 'byteOffset': 72, 'byteLength': 48}],
        'accessors': [{'bufferView': 0, 'count': 6, 'componentType': 5126, 'type': 'VEC3',
                       'min': [-1, -1, 0], 'max': [1, 1, 0]},
                      {'bufferView': 1, 'count': 6, 'componentType': 5126, 'type': 'VEC2'}],
        'textures': [{'source': 0}], 'images': [{'uri': texture.name}],
        'extensionsUsed': ['KHR_materials_unlit'],
        'materials': [{'extensions': {'KHR_materials_unlit': {}}, 'doubleSided': True,
                       'pbrMetallicRoughness': {'baseColorTexture': {'index': 0}}}],
        'meshes': [{'primitives': [{'attributes': {'POSITION': 0, 'TEXCOORD_0': 1}, 'material': 0}]}]}
    source = folder / 'bands.gltf'
    source.write_text(json.dumps(document), encoding='utf-8')
    return source


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--wide', action='store_true', help='use a 16385-pixel texture on supporting GPUs')
    args = parser.parse_args()
    exe = args.exe.resolve(strict=True)
    out = args.output_dir.resolve()
    out.mkdir(parents=True, exist_ok=False)
    width, height = (16385, 4096) if args.wide else (8193, 8192)
    with TemporaryDirectory(dir=out) as folder:
        source = fixture(Path(folder), width, height)
        for label, flags in [('limited', ['--texture-memory-mb', '256']), ('default', [])]:
            cmd = [str(exe), '--model', str(source), '--import-scale', '1', '--width', '400', '--height', '300',
                   '--camera-position', '0', '0', '3', '--camera-target', '0', '0', '0',
                   '--render-technique', 'deferred-raster', '--display-mode', 'lit', '--no-ray-query', '--no-ddgi',
                   '--no-ui', '--hidden', '--validation', '--screenshot-viewport',
                   '--screenshot', str(out / (label + '.png')), *flags]
            result = subprocess.run(cmd, cwd=exe.parent, capture_output=True, timeout=180,
                                    creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
            log = result.stdout + result.stderr
            (out / (label + '.log')).write_bytes(log)
            assert not any(token in log for token in (b'VUID-', b'SYNC-HAZARD', b'Validation Error')), log[-512:]
            if flags:
                assert result.returncode and (b'maxDecodedBytes' in log or b'aggregate decoded' in log), log[-512:]
                continue
            assert result.returncode == 0, log[-512:]
            assets = json.loads((out / 'default.telemetry.json').read_bytes())['assetResidency']
            assert assets['rejectedReservations'] == 0
            assert any(row['residency'] == 'resident' and row['residentBytes'] >= width * height * 4
                       for row in assets['textures']), assets
            print(f'PASS {width} x {height}, {width * height * 4} RGBA bytes, explicit cap respected')


if __name__ == '__main__':
    main()
