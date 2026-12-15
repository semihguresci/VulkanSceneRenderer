"""Numerical checks for the optional direct LLFF renderer without a trained checkpoint."""

import contextlib
import io
import json
import math
from pathlib import Path
import tempfile
import unittest
from unittest import mock

try:
    import numpy as np
    import torch
    import render_llff_tensorf_reference as reference
except ModuleNotFoundError as error:
    if error.name not in ('numpy', 'torch', 'PIL'):
        raise
    raise unittest.SkipTest('Direct LLFF checks require CPU PyTorch, NumPy and Pillow') from error


class ConstantField:
    bounds = torch.tensor([[0., 0., 0.], [3., 4., 12.]])
    settings = {'near_far': [0, 1], 'rayMarch_weight_thres': 0., 'gridSize': [4, 5, 13], 'step_ratio': 1.}

    def __init__(self):
        self.samples = []

    def sample(self, points, views):
        assert torch.is_inference_mode_enabled()
        self.samples.append((points, views))
        # Linear intensities corresponding to 0.025, 0.5 and 1.0 in sRGB.
        linear = torch.tensor([.025 / 12.92, (.555 / 1.055) ** 2.4, 1.])
        return torch.full((len(points),), math.log(2)), linear.expand_as(points)


class DirectReferenceTests(unittest.TestCase):
    def test_scaled_asymmetric_camera_and_projective_displacement(self):
        pose = np.diag([1., -1., -1., 1.])
        pose[:3, 3] = [-.25, .125, .5]
        near, delta = reference.ndc_rays(pose, (4., 6., 3., 2.), (8, 6), (4, 3))
        # Top left samples native (1,1). Its training ray starts at (.25,.125,.5)
        # with direction (.5,1/6,-1). The training near plane is z=-1.
        torch.testing.assert_close(near[0], torch.tensor([1., .5, -1.]))
        torch.testing.assert_close((near + delta)[0], torch.tensor([.5, 2 / 9, 1.]))
        self.assertEqual(near.shape, (12, 3))

    def test_optical_length_and_chunk_boundaries(self):
        directions = torch.tensor([[0., 0., 1.], [0., 2., 0.], [3., 0., 4.]])
        expected = np.outer([.5, .75, 31 / 32], [.025, .5, 1.])
        for chunk in (1, 2, 8):
            with self.subTest(chunk=chunk):
                field = ConstantField()
                count = reference.sample_count(field)
                self.assertEqual(count, 14)
                result = reference.integrate(field, torch.zeros_like(directions), directions, count, chunk)
                np.testing.assert_allclose(result, expected, atol=1e-6)
                self.assertEqual(len(field.samples), math.ceil(3 / chunk))
                points, views = (torch.cat(parts).reshape(3, count - 1, 3) for parts in zip(*field.samples))
                torch.testing.assert_close(points[:, 0], torch.zeros_like(directions))
                torch.testing.assert_close(points[:, -1], directions * (12 / 13))
                torch.testing.assert_close(views[:, 0], torch.nn.functional.normalize(directions))

    def test_small_weights_still_attenuate_later_samples(self):
        class Layers:
            settings = {'near_far': [0., 1.], 'rayMarch_weight_thres': .2}

            def sample(self, points, views):
                return -torch.log(torch.tensor([.875, .25])), torch.ones_like(points)

        result = reference.integrate(Layers(), torch.zeros(1, 3), torch.tensor([[0., 0., 2.]]), 3, 1)
        np.testing.assert_allclose(result, .875 * .75, atol=1e-6)

    def test_invalid_rays_and_settings(self):
        field = ConstantField()
        ray = torch.ones(1, 3)
        for count, chunk in ((1, 1), (2, 0), (2, -1)):
            with self.assertRaises(ValueError):
                reference.integrate(field, ray, ray, count, chunk)
        with self.assertRaises(ValueError):
            reference.ndc_rays(np.eye(4), (1., 1., 1., 1.), (2, 2), (2, 2))
        field.settings = dict(field.settings, step_ratio=0)
        with self.assertRaises(ValueError):
            reference.sample_count(field)

    def test_render_without_prediction_or_photo_files(self):
        with tempfile.TemporaryDirectory() as folder:
            source, output = Path(folder) / 'source', Path(folder) / 'render'
            checkpoint = source / 'checkpoint'
            cameras = source / 'predictions' / 'cameras'
            checkpoint.mkdir(parents=True)
            cameras.mkdir(parents=True)
            metadata = {'dataset_transform': np.diag([-1., 1., 1., 1.]).tolist(), 'white_bg': False,
                        'dataset_metadata': {'type': 'forward-facing', 'id': 'llff'}}
            (checkpoint / 'metadata.json').write_text(json.dumps(metadata), encoding='utf-8')
            (checkpoint / 'tensorf.th').write_bytes(b'test field')
            np.savez(cameras / 'image000.npz', poses=np.eye(4)[:3], intrinsics=[2., 2., 1.5, 1.],
                     image_sizes=[3, 2], camera_models=0, distortion_parameters=[])
            with mock.patch.object(reference.baker, 'TensorVMSplit', return_value=ConstantField()), \
                    contextlib.redirect_stdout(io.StringIO()):
                report = reference.render(source, output, 'fortress', (3, 2), 4)
            self.assertEqual(report, json.loads((output / 'comparison.json').read_text(encoding='utf-8')))
            row, = report['comparisons']
            self.assertNotIn('directVsNetworkPsnr', row)
            self.assertEqual(reference.baker.sha256(output / row['image']), row['imageSha256'])


if __name__ == '__main__':
    unittest.main()
