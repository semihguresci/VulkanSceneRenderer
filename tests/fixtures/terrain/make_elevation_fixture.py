"""Generate small standards-based tiled elevation fixtures using only stdlib."""

from argparse import ArgumentParser
from collections import namedtuple
from pathlib import Path
from struct import pack
from zlib import compress


Band = namedtuple('Band', 'width height format bits predictor kind pixels mask')


def write_raster(path, profile, *, elevation_adjustment=None):
    big = profile == 'point'
    endian = '>' if big else '<'
    directory_count = 'Q' if big else 'H'
    pointer = 'Q' if big else 'I'
    prefix = 16 if big else 8
    stride = 20 if big else 12
    pointer_bytes = 8 if big else 4
    tile_width = 128 if profile == 'large' else 16

    def encoded(fmt, values):
        return pack(endian + fmt * len(values), *values)

    def elevation(x, y):
        if (x, y) == (16, 7):
            return -9999
        height = -30 + x + y if profile == 'integer' else 25 + 0.5 * x + 0.25 * y
        return height if elevation_adjustment is None else height + elevation_adjustment(x, y)

    width, height = (2048, 2048) if profile == 'large' else (32, 16)
    sample_format = 2 if profile == 'integer' else 3
    bits = 16 if profile == 'integer' else 32
    predictor = 2 if profile == 'integer' else 3 if big else 1
    bands = [Band(width, height, sample_format, bits, predictor, 0, elevation, False)]
    if profile == 'ramp':
        bands.append(Band(width, height, 1, 1, 1, 4, lambda x, y: (x, y) != (15, 8), True))
        bands.append(Band(width // 2, height // 2, 3, 32, 1, 1,
                          lambda x, y: elevation(x * 2, y * 2), False))

    def tiles(band):
        for by in range(0, band.height, tile_width):
            for bx in range(0, band.width, tile_width):
                rows = bytearray()
                for y in range(by, by + tile_width):
                    samples = [band.pixels(x, y) if x < band.width and y < band.height else 0
                               for x in range(bx, bx + tile_width)]
                    if band.mask:
                        rows.extend(sum(int(bit) << (7 - index)
                                        for index, bit in enumerate(samples[start:start + 8]))
                                    for start in range(0, tile_width, 8))
                    elif band.predictor == 2:
                        prior = 0
                        for sample in samples:
                            rows.extend(encoded('H', ((sample - prior) & 65535,)))
                            prior = sample
                    elif band.predictor == 3:
                        significant_bytes = [pack('>f', value) for value in samples]
                        planes = [row[plane] for plane in range(4) for row in significant_bytes]
                        rows.extend((value - (planes[index - 1] if index else 0)) & 255
                                    for index, value in enumerate(planes))
                    else:
                        rows.extend(encoded('f', samples))
                yield compress(rows, level=6)

    tags = []
    payloads = []
    for band in bands:
        payload = list(tiles(band))
        payloads.append(payload)
        rows = {}

        def tag(number, type_number, fmt, values):
            rows[number] = (type_number, len(values), encoded(fmt, values))

        tag(254, 4, 'I', [band.kind])
        tag(256, 4, 'I', [band.width])
        tag(257, 4, 'I', [band.height])
        tag(258, 3, 'H', [band.bits])
        tag(259, 3, 'H', [8])
        tag(262, 3, 'H', [4 if band.mask else 1])
        tag(277, 3, 'H', [1])
        tag(284, 3, 'H', [1])
        tag(317, 3, 'H', [band.predictor])
        tag(322, 4, 'I', [tile_width])
        tag(323, 4, 'I', [tile_width])
        tag(324, 16 if big else 4, pointer, [0] * len(payload))
        tag(325, 16 if big else 4, pointer, list(map(len, payload)))
        tag(339, 3, 'H', [band.format])
        if band.kind == 0:
            key_values = {1024: 1, 1025: 2 if big else 1, 3072: 25832,
                          3076: 9001, 4096: 5783, 4099: 9001}
            keys = [1, 1, 1, len(key_values)]
            for key, value in key_values.items():
                keys.extend((key, 0, 1, value))
            tag(34735, 3, 'H', keys)
            rows[42113] = (2, 6, b'-9999\x00')
            if big:
                tag(34264, 12, 'd', [0, 2, 0, 450000, -2, 0, 0, 5410000, 0, 0, 0, 0, 0, 0, 0, 1])
            else:
                tag(33550, 12, 'd', [2, 2, 0])
                tag(33922, 12, 'd', [0, 0, 0, 450000, 5410000, 0])
        tags.append(rows)

    directory_positions = []
    offset = prefix
    count_length = pointer_bytes if big else 2
    for directory in tags:
        directory_positions.append(offset)
        offset += count_length + len(directory) * stride + pointer_bytes
    external = {}
    for index, directory in enumerate(tags):
        for number, (_, _, content) in sorted(directory.items()):
            if len(content) > pointer_bytes:
                offset = (offset + 7) & ~7
                external[index, number] = offset
                offset += len(content)
    for index in reversed(range(len(tags))):
        offsets = []
        for tile in payloads[index]:
            offsets.append(offset)
            offset += len(tile)
        tags[index][324] = (16 if big else 4, len(offsets), encoded(pointer, offsets))

    byte_order = b'MM' if big else b'II'
    header = (encoded('H', [43, 8, 0]) if big else encoded('H', [42]))
    image = bytearray(offset)
    image[:prefix] = byte_order + header + encoded(pointer, [directory_positions[0]])
    for index, entries in enumerate(tags):
        start = directory_positions[index]
        image[start:start + count_length] = encoded(directory_count, [len(entries)])
        start += count_length
        for number, (dtype, count, content) in sorted(entries.items()):
            tag_header = encoded('H', [number, dtype]) + encoded(pointer, [count])
            if len(content) > pointer_bytes:
                address = external[index, number]
                image[address:address + len(content)] = content
                value = encoded(pointer, [address])
            else:
                value = content.ljust(pointer_bytes, bytes(1))
            image[start:start + stride] = tag_header + value
            start += stride
        next_directory = directory_positions[index + 1] if index + 1 < len(tags) else 0
        image[start:start + pointer_bytes] = encoded(pointer, [next_directory])
        blob = tags[index][324][2]
        for tile_index, tile in enumerate(payloads[index]):
            address = int.from_bytes(blob[tile_index * pointer_bytes:(tile_index + 1) * pointer_bytes],
                                     'big' if big else 'little')
            image[address:address + len(tile)] = tile
    path.write_bytes(image)


if __name__ == '__main__':
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('--profile', default='ramp', choices=('ramp', 'point', 'integer', 'large'))
    args = parser.parse_args()
    write_raster(args.output, args.profile)
