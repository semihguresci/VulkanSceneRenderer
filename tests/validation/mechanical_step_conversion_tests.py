"""Check the optional STEP CLI, portable output, and failed publication paths."""

from hashlib import sha256
from importlib.util import find_spec
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
TOOLS = ROOT / 'tools'
FIXTURE = ROOT / 'tests/fixtures/mechanical_step/shared-brackets-ap242.step'
DATA_END = b'ENDSEC;\nEND-ISO-10303-21;'
STANDALONE_WIRE = b'''#9001 = SHAPE_DEFINITION_REPRESENTATION(#9002,#9008);
#9002 = PRODUCT_DEFINITION_SHAPE('','',#9003);
#9003 = PRODUCT_DEFINITION('design','',#9004,#9007);
#9004 = PRODUCT_DEFINITION_FORMATION('','',#9005);
#9005 = PRODUCT('Standalone wire','Standalone wire','',(#9006));
#9006 = PRODUCT_CONTEXT('',#2,'mechanical');
#9007 = PRODUCT_DEFINITION_CONTEXT('part definition',#2,'design');
#9008 = GEOMETRICALLY_BOUNDED_WIREFRAME_SHAPE_REPRESENTATION('',(#11,#9009),#27);
#9009 = GEOMETRIC_CURVE_SET('',(#9010));
#9010 = TRIMMED_CURVE('',#9011,(#9012,PARAMETER_VALUE(0.)),(#9015,PARAMETER_VALUE(2.)),.T.,.PARAMETER.);
#9011 = LINE('',#9012,#9013);
#9012 = CARTESIAN_POINT('',(0.,0.,0.));
#9013 = VECTOR('',#9014,1.);
#9014 = DIRECTION('',(1.,0.,0.));
#9015 = CARTESIAN_POINT('',(2.,0.,0.));
#9016 = PRODUCT_RELATED_PRODUCT_CATEGORY('part',$,(#9005));
'''
FLATNESS_PMI = b'''#10000 = SHAPE_ASPECT('Observed face','',#4,.T.);
#10001 = LENGTH_MEASURE_WITH_UNIT(LENGTH_MEASURE(0.05),#28);
#10002 = FLATNESS_TOLERANCE('Flatness','',#10001,#10000);
'''
sys.path.insert(0, str(TOOLS))

from convert_mechanical_step import publish, reserve_outputs, step_schemas


class MechanicalStepConversionTests(unittest.TestCase):
    def setUp(self):
        directory = TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.work = Path(directory.name)
        self.output = self.work / 'assembly.glb'
        self.report = self.output.with_suffix('.conversion.json')

    def run_converter(self, source, *, without_backend=False):
        isolated = ['-E', '-S'] if without_backend else []
        return subprocess.run([sys.executable, '-B', *isolated, str(TOOLS / 'convert_mechanical_step.py'),
                               str(source), str(self.output)], capture_output=True, text=True, encoding='utf-8')

    def test_header_ignores_comments_and_quoted_keywords(self):
        step = self.work / 'draft.step'
        step.write_bytes(b"ISO-10303-21; HEADER; /* FILE_SCHEMA(('BAD')); */\n"
                         b"FILE_DESCRIPTION(('ENDSEC; It''s a FILE_SCHEMA example'),'2;1');\n"
                         b"FILE_SCHEMA(('AP242_TEST')); ENDSEC; DATA; ENDSEC; END-ISO-10303-21;\n")
        self.assertEqual(step_schemas(step), ['AP242_TEST'])

    def test_missing_backend_reports_failure_and_preserves_outputs(self):
        self.output.write_bytes(b'previous glb')
        self.report.write_bytes(b'previous report')
        result = self.run_converter(FIXTURE, without_backend=True)
        self.assertEqual(result.returncode, 1, result.stderr)
        failure = json.loads(result.stderr)
        self.assertEqual(failure['status'], 'failed')
        self.assertIn('cadquery-ocp-novtk', failure['message'])
        self.assertEqual(self.output.read_bytes(), b'previous glb')
        self.assertEqual(self.report.read_bytes(), b'previous report')

    def test_other_step_protocol_is_rejected_before_backend_load(self):
        step = self.work / 'legacy.stp'
        step.write_bytes(b"ISO-10303-21; HEADER; FILE_SCHEMA(('CONFIG_CONTROL_DESIGN')); ENDSEC;\n")
        result = self.run_converter(step, without_backend=True)
        self.assertEqual(result.returncode, 1, result.stderr)
        failure = json.loads(result.stderr)
        self.assertIn('AP242', failure['message'])
        self.assertEqual(failure['source']['schemas'], ['CONFIG_CONTROL_DESIGN'])
        self.assertFalse(self.output.exists())

    def test_publish_rollback_restores_good_report_if_glb_replace_fails(self):
        self.output.write_bytes(b'previous glb')
        self.report.write_bytes(b'previous report')
        replace = os.replace

        def replace_file(source, destination):
            if destination == self.output:
                raise PermissionError('simulated locked GLB')
            return replace(source, destination)

        with patch('convert_mechanical_step.os.replace', side_effect=replace_file):
            with self.assertRaisesRegex(PermissionError, 'locked GLB'):
                publish(self.output, b'next glb', self.report, {'version': 1})
        self.assertEqual(self.output.read_bytes(), b'previous glb')
        self.assertEqual(self.report.read_bytes(), b'previous report')
        self.assertCountEqual(self.work.iterdir(), [self.output, self.report])

    def test_publish_rejects_a_competing_report_destination(self):
        with patch('convert_mechanical_step.tempfile.gettempdir', return_value=str(self.work)):
            with reserve_outputs(self.output, self.report):
                with self.assertRaisesRegex(OSError, 'Cannot reserve'):
                    with reserve_outputs(self.work / 'other.glb', self.report):
                        self.fail('A second publisher acquired the same report.')
            with reserve_outputs(self.work / 'other.glb', self.report):
                self.assertFalse(self.report.exists())

    @unittest.skipUnless(find_spec('OCP'), 'optional Open CASCADE binding is unavailable')
    def test_real_ap242_report_and_outputs_survive_failed_or_partial_conversion(self):
        result = self.run_converter(FIXTURE)
        self.assertEqual(result.returncode, 0, result.stderr)
        glb = self.output.read_bytes()
        report_data = self.report.read_bytes()
        report = json.loads(report_data)
        fingerprint = report['source']['fingerprint']
        self.assertEqual(fingerprint['sha256'], sha256(FIXTURE.read_bytes()).hexdigest())
        self.assertEqual(report['glb']['sha256'], sha256(glb).hexdigest())
        self.assertEqual(report['source']['lengthUnits'], ['millimetre'])
        self.assertEqual(report['outputCoordinates']['lengthUnit'], 'metre')
        occurrences = {item['name']: item for item in report['identity']['occurrences']}
        self.assertEqual(occurrences['Bracket A']['meshIndex'], occurrences['Bracket B']['meshIndex'])
        self.assertNotEqual(occurrences['Bracket A']['nodeIndex'], occurrences['Bracket B']['nodeIndex'])

        source = FIXTURE.read_bytes()
        without_units, changed = re.subn(rb'(GLOBAL_UNIT_ASSIGNED_CONTEXT\s*\(\s*\(\s*)#\d+,', rb'\1', source)
        self.assertEqual(changed, 3)
        with_wire = source.replace(DATA_END, STANDALONE_WIRE + DATA_END)
        # Keep the authored Bracket B occurrence, but remove the record OCCT uses for its placement.
        placement = b'#382 = CONTEXT_DEPENDENT_SHAPE_REPRESENTATION(#383,#385);\n'
        self.assertEqual(source.count(placement), 1)
        without_placement = source.replace(placement, b'')
        for case, data, code, status, message, units in (
            ('no-units', without_units, 1, 'failed', 'length unit', []),
            ('with-wire', with_wire, 3, 'partial', 'Standalone wire', ['millimetre']),
            ('no-bracket-placement', without_placement, 3, 'partial', 'occurrence', ['millimetre']),
        ):
            with self.subTest(case=case):
                input_path = self.work / f'{case}.step'
                input_path.write_bytes(data)
                result = self.run_converter(input_path)
                self.assertEqual(result.returncode, code, result.stderr)
                failure = json.loads(result.stderr)
                self.assertEqual(failure['status'], status)
                self.assertIn(message, failure['message'])
                self.assertEqual(failure['source']['lengthUnits'], units)
                self.assertEqual(self.output.read_bytes(), glb)
                self.assertEqual(self.report.read_bytes(), report_data)

    @unittest.skipUnless(find_spec('OCP'), 'optional Open CASCADE binding is unavailable')
    def test_real_ap242_reports_unconverted_pmi(self):
        source = self.work / 'with-pmi.step'
        source.write_bytes(FIXTURE.read_bytes().replace(DATA_END, FLATNESS_PMI + DATA_END))
        result = self.run_converter(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        report = json.loads(self.report.read_bytes())
        self.assertTrue(any('PMI' in warning for warning in report['warnings']), report)
        self.assertEqual([item['name'] for item in report['identity']['occurrences']],
                         ['Shared bracket assembly', 'Bracket A', 'Bracket B', 'Spacer C'])


if __name__ == '__main__':
    unittest.main()
