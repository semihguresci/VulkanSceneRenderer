"""Exercise the site capture package schema with local photos and survey evidence."""

from copy import deepcopy
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import unittest

from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from site_capture_package import (SCHEMA, VERSION, capture_coverage, fingerprint_file, load_capture_package,
                                  validate_capture_package)


IDENTITY = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]


class SiteCapturePackageTest(unittest.TestCase):
    def setUp(self):
        temporary = TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        frames = []
        for index, (source, split) in enumerate((('groundPhoto', 'train'), ('dronePhoto', 'train'),
                                                 ('videoFrame', 'heldOut'))):
            name = f'{source}.png'
            Image.new('RGB', (12, 9), (50 + index, 60, 70)).save(self.root / name)
            pose = IDENTITY.copy()
            pose[12] = index * 0.1
            frames.append({
                'id': source, 'source': source, 'split': split, 'image': self.reference(name),
                'width': 12, 'height': 9, 'fx': 10, 'fy': 11, 'cx': 5.3, 'cy': 4.9,
                'distortion': None, 'sourceFromCamera': pose,
                'clock': 'inspection-clock', 'timestampNanoseconds': index * 7000,
            })
        frames[0]['distortion'] = [0.05, 0.02, 0, 0, 0]
        frames[0]['gnss'] = {'longitudeDegrees': 6.05, 'latitudeDegrees': 49.35, 'heightMetres': 310,
                             'heightReference': 'EPSG:9895', 'horizontalAccuracyMetres': 0.2}
        (self.root / 'measured.xyz').write_text('0 0 0\n1 0 0\n0 0 1\n', encoding='utf-8')
        scan_pose = IDENTITY.copy()
        scan_pose[0] = scan_pose[5] = scan_pose[10] = 0.01
        self.package = {
            'schema': SCHEMA, 'version': VERSION, 'captureId': 'survey-sample', 'sourceAxes': 'zUp',
            'metricScale': {'status': 'measured', 'metresPerSourceUnit': 0.1, 'method': 'measured survey'},
            'frames': frames,
            'scans': [{'kind': 'lidar', 'sourceFromScan': scan_pose, 'file': self.reference('measured.xyz'),
                       'confidence': {'field': 'batchConfidence', 'minimum': 0, 'maximum': 1}}],
            'survey': {'horizontalReference': 'EPSG:2169', 'verticalReference': 'EPSG:9895',
                       'axisOrder': 'eastingNorthingHeight', 'metresPerSurveyUnit': 1,
                       'controls': [{'source': [0, 0, 0], 'surveyTarget': [60000, 70000, 300], 'checkOnly': True}]},
        }

    def reference(self, name):
        return {'path': name, 'fingerprint': fingerprint_file(self.root / name)}

    def test_round_trip_preserves_camera_scan_and_survey_metadata(self):
        manifest = self.root / 'capture.json'
        manifest.write_text(json.dumps(self.package), encoding='utf-8')
        capture = load_capture_package(manifest)
        self.assertEqual(capture, self.package)
        coverage = capture_coverage(capture)
        self.assertEqual(coverage['splitCounts'], {'train': 2, 'heldOut': 1})
        self.assertEqual(coverage['sourceCounts'], {'groundPhoto': 1, 'dronePhoto': 1, 'videoFrame': 1})
        self.assertEqual(coverage['framesWithTimestamps'], 3)
        self.assertEqual(coverage['framesWithGnss'], 1)
        self.assertEqual(coverage['scansWithConfidence'], 1)
        self.assertEqual(coverage['surveyCheckControlCount'], 1)
        self.assertEqual(coverage['warnings'], [])

    def test_train_only_capture_reports_missing_held_out_frames(self):
        self.package['frames'].pop()
        capture = validate_capture_package(self.package, self.root)
        coverage = capture_coverage(capture)
        self.assertEqual(coverage['splitCounts'], {'train': 2, 'heldOut': 0})
        self.assertIn('No held-out frames are available for image comparison.', coverage['warnings'])

    def test_rejects_modified_file_of_same_size(self):
        image = self.root / 'groundPhoto.png'
        data = bytearray(image.read_bytes())
        data[-1] ^= 1
        image.write_bytes(data)
        with self.assertRaisesRegex(ValueError, 'SHA-256 or byte size does not match'):
            validate_capture_package(self.package, self.root)

    def test_rejects_paths_outside_package(self):
        for name in ('../outside.png', '/outside.png', 'C:/outside.png'):
            with self.subTest(path=name):
                self.package['frames'][0]['image']['path'] = name
                with self.assertRaisesRegex(ValueError, 'inside the capture package'):
                    validate_capture_package(self.package, self.root)

    def test_rejects_same_file_in_both_splits(self):
        self.package['frames'][-1]['image'] = deepcopy(self.package['frames'][0]['image'])
        with self.assertRaisesRegex(ValueError, 'file is already referenced'):
            validate_capture_package(self.package, self.root)

    def test_reports_duplicate_image_bytes_across_split_paths(self):
        (self.root / 'videoFrame.png').write_bytes((self.root / 'groundPhoto.png').read_bytes())
        self.package['frames'][-1]['image'] = self.reference('videoFrame.png')
        capture = validate_capture_package(self.package, self.root)
        coverage = capture_coverage(capture)
        self.assertEqual(coverage['sharedSplitImageCount'], 1)
        self.assertIn('The training and held-out splits share identical image content.', coverage['warnings'])

    def test_rejects_a_reflected_held_out_pose(self):
        self.package['frames'][-1]['sourceFromCamera'][0] = -1
        with self.assertRaisesRegex(ValueError, 'proper rotation without a reflection'):
            validate_capture_package(self.package, self.root)

    def test_rejects_resolution_mismatch_with_valid_receipt(self):
        self.package['frames'][-1]['width'] = 13
        with self.assertRaisesRegex(ValueError, 'image dimensions .* do not match calibration'):
            validate_capture_package(self.package, self.root)


if __name__ == '__main__':
    unittest.main()
