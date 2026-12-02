"""Pack sampled density and scene-linear radiance into a version 1 .vsrnerf file."""

import argparse
import hashlib
import math
import os
from pathlib import Path
import struct
import tempfile

import numpy as np


HEADER = struct.Struct('<8s6IQ22d32s')
DEGREE = {4: 0, 13: 1, 28: 2}
IDENTITY = (1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1)


def write_nerf_grid(output, grid, lower, upper, raw_source_from_training=IDENTITY):
    grid = np.asanyarray(grid)
    if grid.ndim != 4 or grid.shape[-1] not in DEGREE or grid.dtype.kind not in 'fiu':
        raise ValueError('grid must be numeric Z × Y × X × C, with C equal to 4, 13 or 28')
    z, y, x, channels = grid.shape
    if not all(2 <= dimension <= 192 for dimension in (x, y, z)) or grid.size * 4 > 64 * (1 << 20):
        raise ValueError('grid dimensions must be in [2, 192] and the float32 payload must fit in 64 MiB')
    lower, upper = tuple(lower), tuple(upper)
    pose = tuple(raw_source_from_training)
    if len(lower) != 3 or len(upper) != 3 or not all(math.isfinite(value) for value in (*lower, *upper)):
        raise ValueError('bounds must have three finite coordinates per corner')
    if not all(a < b and math.isfinite(b - a) for a, b in zip(lower, upper, strict=True)):
        raise ValueError('bounds must have a finite positive extent on each axis')
    if (len(pose) != 16 or not all(math.isfinite(value) for value in pose) or
            tuple(pose[index] for index in (3, 7, 11, 15)) != (0, 0, 0, 1)):
        raise ValueError('training-to-source pose must be a finite, column-major affine matrix')
    scale = math.hypot(*pose[:3])
    if not math.isfinite(scale) or scale == 0:
        raise ValueError('training-to-source pose must have a finite positive scale')
    columns = np.array(pose).reshape(4, 4)[:3, :3] / scale
    if (not np.isfinite(columns).all() or
            np.max(np.abs(columns @ columns.T - np.eye(3))) > 1e-8 or np.linalg.det(columns) <= 0):
        raise ValueError('training-to-source pose must use a proper rotation and uniform scale')

    with np.errstate(over='ignore'):
        cells = np.ascontiguousarray(grid, dtype='<f4')
    if not np.isfinite(cells).all() or (cells[..., :4] < 0).any() or (np.abs(cells[..., 1:]) > 4096).any():
        raise ValueError('density and direct RGB must be finite and nonnegative, with all RGB coefficients in ±4096')
    payload = memoryview(cells).cast('B')
    header = HEADER.pack(b'VSRNERF\0', 1, 0, x, y, z, DEGREE[channels], len(payload), *lower, *upper, *pose,
                         hashlib.sha256(payload).digest())
    output = Path(output).absolute()
    with tempfile.TemporaryDirectory(prefix='.nerf-pack-', dir=output.parent) as stage:
        staged = Path(stage) / 'grid.vsrnerf'
        with staged.open('wb') as stream:
            stream.write(header)
            stream.write(payload)
        if os.name == 'nt':
            staged.rename(output)
        else:
            os.link(staged, output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('grid', type=Path, help='NumPy .npy array of Z, Y, X, channel samples')
    parser.add_argument('output', type=Path, help='new .vsrnerf file')
    parser.add_argument('--bounds', nargs=6, type=float, required=True, metavar=('MINX', 'MINY', 'MINZ', 'MAXX', 'MAXY', 'MAXZ'))
    parser.add_argument('--raw-source-from-training', nargs=16, type=float, default=IDENTITY, metavar='M',
                        help='column-major affine matrix from training coordinates to raw capture coordinates')
    args = parser.parse_args()
    try:
        grid = np.load(args.grid, mmap_mode='r', allow_pickle=False)
        write_nerf_grid(args.output, grid, args.bounds[:3], args.bounds[3:], args.raw_source_from_training)
    except (ValueError, OSError) as error:
        parser.error(str(error))


if __name__ == '__main__':
    main()
