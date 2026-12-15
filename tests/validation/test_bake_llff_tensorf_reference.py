"""Numerical checks for the optional LLFF grid baker without a trained checkpoint."""

import sys
import unittest
from unittest import mock

try:
    import numpy as np
    import torch
    import bake_llff_tensorf_reference as baker
except ModuleNotFoundError as error:
    if error.name not in ('numpy', 'torch', 'PIL'):
        raise
    raise unittest.SkipTest('LLFF bake checks require CPU PyTorch, NumPy and Pillow') from error


class GridBakeTests(unittest.TestCase):
    def test_padding_uses_only_original_neighbors_across_slab_edges(self):
        grid = np.zeros((33, 2, 2, 4), dtype='<f4')
        grid[15, 0, 0] = (1, 1, 0, 0)
        grid[17, 1, 1] = (3, 0, 0, 1)
        grid[32, 1, 0] = (2, 0, 1, 0)
        original = grid.copy()
        baker.pad_empty_colors(grid)
        np.testing.assert_array_equal(grid[..., 0], original[..., 0])
        occupied = original[..., 0] > 0
        np.testing.assert_array_equal(grid[occupied], original[occupied])
        np.testing.assert_array_equal(grid[16, 1, 0], [0, .25, 0, .75])
        np.testing.assert_array_equal(grid[14, 1, 1], [0, 1, 0, 0])
        np.testing.assert_array_equal(grid[31, 0, 1], [0, 0, 1, 0])
        self.assertFalse(grid[:14].any())
        self.assertFalse(grid[19:31].any())
        self.assertTrue(np.isfinite(grid).all())

    def test_empty_corner_keeps_ray_opacity_and_avoids_darkening(self):
        class HalfField:
            def sample(self, ndc, view):
                sigma = (ndc[:, 0] > 0).float()
                return sigma, sigma[:, None] * torch.tensor([.25, .5, 1.])

        lo, hi = (-1., -1., -3.), (1., 1., -1.)
        args = (HalfField(), (2, 2, 2), lo, hi, (1., 1.))
        legacy = baker.bake(*args, legacy=True)
        padded = baker.bake(*args)
        self.assertFalse(legacy[:, :, 1].any())
        np.testing.assert_array_equal(legacy[..., 0], padded[..., 0])
        ray = (lo, hi, np.diag([1., -1., -1., 1.]), (1., 1., .5, .5), (1, 1))
        dim, original_alpha = baker.render_grid(legacy, *ray)
        rgb, alpha = baker.render_grid(padded, *ray)
        self.assertGreater(alpha.item(), 0)
        np.testing.assert_array_equal(alpha, original_alpha)
        np.testing.assert_allclose(rgb[0, 0], alpha.item() * np.array([.25, .5, 1.]), rtol=1e-6)
        np.testing.assert_allclose(rgb, 2 * dim, rtol=1e-6)

    def test_default_and_legacy_dimensions_allow_explicit_override(self):
        for legacy, dimensions in ((False, (192, 144, 151)), (True, (152, 112, 192))):
            for custom in (False, True):
                argv = ['baker', 'source', 'output', '--scene', 'fortress']
                if legacy:
                    argv.append('--legacy')
                if custom:
                    argv.extend(['--dimensions', '8', '6', '4'])
                with self.subTest(argv=argv), mock.patch.object(sys, 'argv', argv), \
                        mock.patch.object(torch, 'set_num_threads'), mock.patch.object(baker, 'bake_benchmark') as run:
                    baker.main()
                    self.assertEqual(tuple(run.call_args.args[3]), (8, 6, 4) if custom else dimensions)
                    self.assertEqual(run.call_args.kwargs['legacy'], legacy)


if __name__ == '__main__':
    unittest.main()
