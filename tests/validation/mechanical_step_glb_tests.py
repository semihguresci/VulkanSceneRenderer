"""Standard-library verification of mechanical STEP binary glTF output."""

from dataclasses import replace
from hashlib import sha256
import json
import math
from pathlib import Path
import struct
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))

from mechanical_step_data import IDENTITY_TRANSFORM, StepAssembly, StepNode, StepPart, StepPrimitive
from mechanical_step_glb import build_glb


DIGEST = sha256(b'project-owned STEP fixture').hexdigest()
ROTATED_ROOT = (0., 1., 0., 0., -1., 0., 0., 0., 0., 0., 1., 0., 20., 30., 40., 1.)
PLACEMENT = IDENTITY_TRANSFORM[:12] + (5., 10., 15., 1.)
BLUE = (.2, .3, .8, 1.)
RED = (.8, .1, .08, .75)


def assembly():
    primitive = StepPrimitive([(0., 0., 0.), (20., 0., 0.), (0., 5., 0.)],
                              [0, 1, 2], BLUE, [(0., 0., 2.)] * 3)
    part = StepPart('product:1', 'Boulon', [primitive], source_entity=42)
    root = StepNode('plant', '0:1', 'Root assembly', transform=ROTATED_ROOT, children=[
        StepNode('left', '0:1:1', 'Left occurrence', transform=PLACEMENT, part_key=part.key, source_entity=82),
        StepNode('right', '0:1:2', 'Right occurrence', part_key=part.key),
        StepNode('carrier', '0:1:3', 'Colored carrier', color=RED, children=[
            StepNode('override', '0:1:3:1', 'Colored occurrence', part_key=part.key),
        ]),
    ])
    return StepAssembly([root], {part.key: part}, ['millimetre'], [])


def multiply(transform, point):
    return tuple(sum(transform[4 * column + row] * point[column] for column in range(3)) + transform[12 + row]
                 for row in range(3))


class MechanicalStepGlbTest(unittest.TestCase):
    def unpack(self, blob):
        self.assertEqual(struct.unpack_from('<4sII', blob), (b'glTF', 2, len(blob)))
        json_size, chunk = struct.unpack_from('<I4s', blob, 12)
        self.assertEqual((json_size % 4, chunk), (0, b'JSON'))
        gltf = json.loads(blob[20:20 + json_size])
        offset = json_size + 20
        bin_size, chunk = struct.unpack_from('<I4s', blob, offset)
        self.assertEqual((bin_size % 4, chunk), (0, b'BIN\0'))
        binary = blob[offset + 8:]
        self.assertEqual(len(binary), bin_size)
        byte_length = gltf['buffers'][0]['byteLength']
        self.assertLess(bin_size - byte_length, 4)
        self.assertEqual(binary[byte_length:], b'\0' * (bin_size - byte_length))
        self.assertTrue(all(view['byteOffset'] % 4 == 0 and view['byteOffset'] + view['byteLength'] <= byte_length
                            for view in gltf['bufferViews']))
        return gltf, binary

    def read_vectors(self, gltf, binary, index):
        accessor = gltf['accessors'][index]
        self.assertEqual((accessor['componentType'], accessor['type']), (5126, 'VEC3'))
        view = gltf['bufferViews'][accessor['bufferView']]
        self.assertEqual(view['byteLength'], accessor['count'] * 12)
        start = view['byteOffset']
        return list(struct.iter_unpack('<3f', binary[start:start + view['byteLength']]))

    def test_portable_binary_hierarchy_scale_and_stable_identities(self):
        source = assembly()
        blob, report = build_glb(source, DIGEST)
        self.assertEqual(build_glb(source, DIGEST), (blob, report))
        gltf, binary = self.unpack(blob)
        self.assertEqual(gltf['asset']['version'], '2.0')
        self.assertEqual(gltf['asset']['extras'], {
            'sourceSha256': DIGEST, 'sourceUnits': ['millimetre'], 'outputUnits': 'metres',
        })
        self.assertEqual(gltf['scenes'], [{'nodes': [0]}])
        nodes = gltf['nodes']
        self.assertEqual(nodes[0]['children'], [1, 2, 3])
        self.assertEqual(nodes[3]['children'], [4])
        self.assertEqual(nodes[1]['mesh'], nodes[2]['mesh'])
        self.assertNotEqual(nodes[1]['mesh'], nodes[4]['mesh'])
        source_mesh, color_mesh = gltf['meshes']
        self.assertEqual(source_mesh['name'], 'Boulon')
        base, colored = source_mesh['primitives'][0], color_mesh['primitives'][0]
        self.assertEqual((base['attributes'], base['indices']), (colored['attributes'], colored['indices']))
        self.assertNotEqual(base['material'], colored['material'])
        blue, red = gltf['materials']
        self.assertEqual(tuple(blue['pbrMetallicRoughness']['baseColorFactor']), BLUE)
        self.assertEqual(tuple(red['pbrMetallicRoughness']['baseColorFactor']), RED)
        self.assertEqual(red['alphaMode'], 'BLEND')

        position = base['attributes']['POSITION']
        points = self.read_vectors(gltf, binary, position)
        self.assertEqual(gltf['accessors'][position]['min'], [min(axis) for axis in zip(*points)])
        self.assertEqual(gltf['accessors'][position]['max'], [max(axis) for axis in zip(*points)])
        normals = self.read_vectors(gltf, binary, base['attributes']['NORMAL'])
        self.assertEqual(normals, [(0., 1., 0.)] * 3)
        local = [multiply(nodes[1]['matrix'], point) for point in points]
        world = [multiply(nodes[0]['matrix'], point) for point in local]
        self.assertAlmostEqual(math.dist(world[0], world[1]), .02, places=9)
        for actual, expected in zip(world[0], (.01, .055, -.035), strict=True):
            self.assertAlmostEqual(actual, expected)
        for actual, expected in zip(world[1], (.01, .055, -.055), strict=True):
            self.assertAlmostEqual(actual, expected)

        part, = report['parts']
        self.assertEqual((part['partKey'], part['sourceEntity'], part['meshIndices'], part['triangleCount']),
                         ('product:1', 42, [0, 1], 1))
        self.assertEqual(part['partId'], nodes[1]['extras']['partId'])
        self.assertEqual(part['partId'], source_mesh['extras']['partId'])
        self.assertEqual(part['partId'], color_mesh['extras']['partId'])
        self.assertTrue(part['partId'].startswith(f'step:{DIGEST}:'))
        self.assertNotEqual(part['partId'], build_glb(source, 'a' * 64)[1]['parts'][0]['partId'])
        occurrences = report['occurrences']
        self.assertEqual([row['nodeIndex'] for row in occurrences], list(range(5)))
        self.assertEqual([row['parentOccurrenceKey'] for row in occurrences], [None, 'plant', 'plant', 'plant', 'carrier'])
        self.assertEqual((occurrences[1]['sourceLabel'], occurrences[1]['sourceEntity']), ('0:1:1', 82))
        self.assertFalse(any('uri' in buffer for buffer in gltf['buffers']))

    def test_index_type_leaves_out_reserved_primitive_restart_value(self):
        source = assembly()
        primitive = source.parts['product:1'].primitives[0]
        primitive.normals = None
        primitive.positions = primitive.positions + [(0., 0., 0.)] * (65535 - len(primitive.positions)) + [(0., 25., 0.)]
        primitive.indices = [0, 1, 65535]
        gltf, binary = self.unpack(build_glb(source, DIGEST)[0])
        primitive = gltf['meshes'][0]['primitives'][0]
        accessor = gltf['accessors'][primitive['indices']]
        view = gltf['bufferViews'][accessor['bufferView']]
        self.assertEqual((accessor['componentType'], view['byteLength']), (5125, 12))
        self.assertEqual(struct.unpack_from('<3I', binary, view['byteOffset']), (0, 1, 65535))

    def test_rejects_invalid_geometry_or_source_mapping(self):
        source = assembly()
        part = source.parts['product:1']
        primitive = part.primitives[0]
        invalid = (
            replace(primitive, positions=[(0., 0., float('inf'))] + primitive.positions[1:]),
            replace(primitive, positions=[(1e200, 0., 0.)] + primitive.positions[1:]),
            replace(primitive, indices=[0, 2, 3]),
            replace(primitive, indices=[0, -1, 2]),
            replace(primitive, indices=[0, 1]),
            replace(primitive, color=(-.001, 0., 0., 1.)),
            replace(primitive, normals=primitive.normals[:2]),
            replace(primitive, normals=[(0., 0., 0.)] * 3),
        )
        for geometry in invalid:
            with self.subTest(geometry=geometry), self.assertRaises(ValueError):
                build_glb(replace(source, parts={part.key: replace(part, primitives=[geometry])}), DIGEST)
        with self.assertRaisesRegex(ValueError, 'unknown or mismatched part'):
            build_glb(replace(source, parts={}), DIGEST)
        with self.assertRaisesRegex(ValueError, 'SHA-256'):
            build_glb(source, 'x' * 64)

    def test_rejects_shear_cyclic_occurrences_and_out_of_range_world(self):
        source = assembly()
        root = source.roots[0]
        shear = list(IDENTITY_TRANSFORM)
        shear[4] = .2
        with self.assertRaisesRegex(ValueError, 'shear'):
            build_glb(replace(source, roots=[replace(root, transform=tuple(shear))]), DIGEST)
        root.children.append(root)
        with self.assertRaisesRegex(ValueError, 'cyclic'):
            build_glb(source, DIGEST)
        root.children.pop()
        scaled = list(IDENTITY_TRANSFORM)
        scaled[0] = scaled[5] = scaled[10] = 1e20
        root.transform = root.children[0].transform = tuple(scaled)
        with self.assertRaisesRegex(ValueError, 'world placement'):
            build_glb(source, DIGEST)


if __name__ == '__main__':
    unittest.main()
