"""Numerical controls for the Belval Gaussian baker, with no external data download."""

from pathlib import Path
import tempfile
import unittest

try:
    import numpy as np
    import bake_belval_gaussian_tiles as baker
except ModuleNotFoundError as error:
    if error.name not in ('cv2', 'numpy', 'PIL'):
        raise
    raise unittest.SkipTest('Belval baker checks require NumPy, OpenCV and Pillow') from error


class BelvalBakerTests(unittest.TestCase):
    def test_exact_native_heights_and_interpolated_plane(self):
        y, x = np.indices((12, 12))
        plane = 300. + x * .25 + y * .5
        district = plane[1::3, 1::3]
        campus = plane[4:8, 4:8].copy()
        campus[1, 2] += .75
        valid = np.ones_like(district, dtype=bool)
        dense, mask, measured = baker.dense_heights(district, valid, campus)
        self.assertTrue(mask.all())
        self.assertEqual(measured, 16 + 16 - 4)
        np.testing.assert_array_equal(dense[1::3, 1::3], district)
        np.testing.assert_array_equal(dense[4:8, 4:8], campus)
        np.testing.assert_allclose(dense[1:4, 1:-1], plane[1:4, 1:-1], rtol=0, atol=1e-6)
        slope = baker.normals(dense, mask, .5)[2, 2]
        np.testing.assert_allclose(slope, np.array([-.5, 1., -1.]) / 1.5, atol=1e-6)
        campus[0, 0] += .01
        with self.assertRaisesRegex(ValueError, 'disagree'):
            baker.dense_heights(district, valid, campus)

    def test_nodata_does_not_spread_or_get_filled(self):
        district = np.full((4, 4), 310.)
        district[0, 0] = -9999.
        valid = district != -9999.
        dense, mask, measured = baker.dense_heights(district, valid, np.full((4, 4), 310.))
        np.testing.assert_array_equal(mask, np.repeat(np.repeat(valid, 3, 0), 3, 1))
        np.testing.assert_allclose(dense[mask], 310., rtol=0, atol=1e-6)
        self.assertEqual(measured, 15 + 16 - 4)

    def test_tiled_and_static_payloads_match_for_both_hierarchies(self):
        for strides, expected in ((baker.LEVEL_STRIDES, [1, 4, 16, 144]),
                                  (baker.LEGACY_STRIDES, [1, 4, 16, 64])):
            with self.subTest(strides=strides), tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                side = 4 * strides[0]
                axis = (np.arange(side) + .5) * 1500 / side - 750
                x, z = np.meshgrid(axis, axis)
                positions = np.stack((x, .01 * x + .02 * z, z), axis=-1)
                valid = np.ones((side, side), dtype=bool)
                valid[0, 0] = False
                normal = baker.normals(positions[..., 1], valid, 1500 / side)
                colors = np.random.default_rng(42).random(positions.shape)
                levels = [baker.level_samples(positions, normal, colors, valid, stride) for stride in strides]
                package, levels, _ = baker.create_tiles(root, levels, baker.PROVENANCE)
                self.assertEqual([level['tiles'] for level in levels], expected)
                self.assertEqual(levels[-1]['splats'], side * side - 1)
                tiles = package['tiles']
                for parent in tiles:
                    for child in parent['children']:
                        self.assertGreater(parent['geometricError'], tiles[child]['geometricError'])
                proof = baker.reference_report(root, package, positions, normal, colors, valid)
                self.assertTrue(proof['leafCentersAndAllAttributesExact'] and proof['coverageMaskExact'])
                self.assertEqual(proof['samples'], side * side - 1)
                faults = baker.make_fault_variants(root, package, strides[0])
                self.assertFalse((root / faults['missing']['path']).exists())
                corrupt = faults['corrupt']
                original = root / 'tiles' / (corrupt['tileId'] + '.spz')
                self.assertNotEqual(baker.fingerprint(root / corrupt['path']), baker.fingerprint(original))


if __name__ == '__main__':
    unittest.main()
