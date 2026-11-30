"""Verify metric clearance and BCF witnesses through the Vulkan IFC workflow."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import tempfile
import xml.etree.ElementTree as ET

from bim_hard_clash_runtime_regression import guid, record_capture, save_json


FACES = ((1, 3, 2), (1, 4, 3), (5, 6, 7), (5, 7, 8), (1, 2, 6), (1, 6, 5),
         (2, 3, 7), (2, 7, 6), (3, 4, 8), (3, 8, 7), (4, 1, 5), (4, 5, 8))
CHECKS = {
    1: ('Gap', .075, (guid(1), guid(2))),
    2: ('Gap', .075, (guid(1), guid(2))),
    3: ('Gap', .075, (guid(1), guid(2))),
    4: None,
    5: ('Contact', 0., (guid(5), guid(6))),
    6: ('Penetration', 0., (guid(7), guid(8))),
}


def write_model(path):
    records = [
        "ISO-10303-21;", "HEADER;", "FILE_DESCRIPTION(('Clearance regression'),'2;1');",
        "FILE_NAME('clearance.ifc','2026-01-01T00:00:00',('Container'),('Container'),'Test','Test','');",
        "FILE_SCHEMA(('IFC4'));", "ENDSEC;", "DATA;",
        '#1=IFCSIUNIT(*,.LENGTHUNIT.,.MILLI.,.METRE.);', '#2=IFCUNITASSIGNMENT((#1));',
        "#3=IFCPROJECT('0AAAAAAAAAAAAAAAAAAAAA',$,'Clearance fixture',$,$,$,$,(#9),#2);",
        '#4=IFCCARTESIANPOINT((0.,0.,0.));', '#5=IFCDIRECTION((0.,0.,1.));',
        '#6=IFCDIRECTION((1.,0.,0.));', '#7=IFCAXIS2PLACEMENT3D(#4,#5,#6);',
        '#8=IFCLOCALPLACEMENT($,#7);', "#9=IFCGEOMETRICREPRESENTATIONCONTEXT($,'Model',3,1.E-5,#7,$);",
    ]
    boxes = (
        ('Gap A', 0, 0, 0, 1000), ('Gap B', 1075, 0, 0, 1000),
        ('Limit A', 5000, 0, 0, 1000), ('Limit B', 6100, 0, 0, 1000),
        ('Contact A', 10000, 0, 0, 1000), ('Contact B', 11000, 0, 0, 1000),
        ('Outer', 15000, 0, 0, 1000), ('Contained', 15300, 300, 300, 400),
    )
    face_list = ','.join(f'({a},{b},{c})' for a, b, c in FACES)
    for number, (name, x, y, z, size) in enumerate(boxes, start=1):
        record = 10 * number
        offsets = ((0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0),
                   (0, 0, 1), (1, 0, 1), (1, 1, 1), (0, 1, 1))
        points = ','.join(f'({x + a * size}.,{y + b * size}.,{z + c * size}.)' for a, b, c in offsets)
        records += [
            f'#{record}=IFCCARTESIANPOINTLIST3D(({points}));',
            f'#{record + 1}=IFCTRIANGULATEDFACESET(#{record},$,.T.,({face_list}),$);',
            f"#{record + 2}=IFCSHAPEREPRESENTATION(#9,'Body','Tessellation',(#{record + 1}));",
            f'#{record + 3}=IFCPRODUCTDEFINITIONSHAPE($,$,(#{record + 2}));',
            f"#{record + 4}=IFCBUILDINGELEMENTPROXY('{guid(number)}',$,'{name}',$,$,#8,#{record + 3},$,.NOTDEFINED.);",
        ]
    path.write_text('\n'.join([*records, 'ENDSEC;', 'END-ISO-10303-21;', '']), encoding='ascii')


def write_sequence(path, viewpoint, layers):
    def start(frame, first, second):
        return {'frame': frame, 'bimClash': {'action': 'start', 'guidsA': [guid(first)], 'guidsB': [guid(second)],
                                            'minimumClearanceMeters': .1, 'wait': True}}

    save_json(path, {'schemaVersion': 1, 'frames': 6, 'events': [
        start(1, 1, 2) | {'bimViewpoint': {'action': 'import', 'path': str(layers)}},
        {'frame': 2, 'bimClash': {'action': 'select', 'result': 0}},
        {'frame': 3, 'bimClash': {'action': 'export', 'path': str(viewpoint)}},
        start(4, 3, 4), start(5, 5, 6), start(6, 7, 8),
    ], 'sampleFrames': [3], 'telemetryFrames': list(CHECKS)})


def viewport_frame(base, frame):
    return base if frame == max(CHECKS) else base.with_name(f'{base.stem}.frame-{frame:04d}{base.suffix}')


def check_witness_overlay(png, state, gap):
    from PIL import Image

    metadata = json.loads(Path(f'{png}.capture.json').read_bytes())
    assert metadata['includesUi'], metadata
    columns = state['camera']['unjitteredViewProjColumns']
    with Image.open(png) as opened:
        image = opened.convert('RGB')
    width, height = image.size
    points = []
    for point in (gap['firstPoint'], gap['secondPoint']):
        clip = [sum(column[row] * value for column, value in zip(columns, [*point, 1.], strict=True))
                for row in range(4)]
        assert clip[3] > 0., clip
        points.append(((.5 + .5 * clip[0] / clip[3]) * width, (.5 - .5 * clip[1] / clip[3]) * height))
    x, y = (sum(values) / 2 for values in zip(*points, strict=True))
    region = image.crop((round(x) - 6, round(y) - 5, round(x) + 7, round(y) + 6))
    cyan = sum(count for count, (red, green, blue) in region.getcolors(maxcolors=143)
               if blue > 225 and green > 195 and blue > red + 20)
    assert cyan >= 10, f'Missing clearance witness between projected endpoints {points}'


def validate(output, base, viewpoint, source_hash):
    witnesses = {}
    for frame, expected in CHECKS.items():
        state = json.loads(viewport_frame(base, frame).with_suffix('.telemetry.json').read_bytes())
        clash = state['bimClash']
        assert state['validationEnabled'] and clash['status'] == 'complete', state
        assert clash['minimumClearanceMeters'] == .1 and not clash['pairLimitReached'], clash
        assert clash['skippedElements'] == 0 and clash['failedPairs'] == 0, clash
        if expected is None:
            assert clash['pairs'] == [], clash
            continue
        relation, clearance, guids = expected
        assert clash['candidatePairs'] == 1 and clash['triangleTests'] > 0, clash
        pair, = clash['pairs']
        assert sorted(pair['objects']) == list(guids), pair
        gap = pair['clearance']
        assert gap['relation'] == relation and math.isclose(gap['distanceMeters'], clearance, abs_tol=1e-6), gap
        points = gap['firstPoint'], gap['secondPoint']
        if relation == 'Gap':
            # This run displays the IFC at scale 2. IFC millimetres and the
            # display transform both have to be accounted for in the result.
            assert math.isclose(math.dist(*points), .15, abs_tol=2e-6), gap
            assert math.isclose(points[0][0], 2., abs_tol=1e-6), gap
            assert math.isclose(points[1][0], 2.15, abs_tol=1e-6), gap
        if frame == 3:
            check_witness_overlay(viewport_frame(base, frame), state, gap)
        if relation == 'Penetration':
            assert math.isclose(math.dist(*points), .6, abs_tol=2e-6), gap
        witnesses[frame] = gap

    root = ET.parse(viewpoint).getroot()
    selected = sorted(part.attrib['IfcGuid'] for part in root.findall('./Components/Selection/Component'))
    assert selected == [guid(1), guid(2)], selected
    a = root.findtext('./Lines/Line/StartPoint/X')
    b = root.findtext('./Lines/Line/EndPoint/X')
    assert math.isclose(float(a), 1., abs_tol=1e-6) and math.isclose(float(b), 1.075, abs_tol=1e-6), (a, b)
    companion = ET.parse(f'{viewpoint}.container.xml').getroot()
    assert companion.attrib['VisualizationSha256'] == hashlib.sha256(viewpoint.read_bytes()).hexdigest()
    save_json(output / 'clearance-proof.json', {'fixtureSha256': source_hash, 'importScale': 2, 'witnesses': witnesses,
                                             'exactLimitMeets': True, 'bcfWitnessMetreX': [float(a), float(b)]})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--renderer', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--generate-only', action='store_true')
    parser.add_argument('--managed-output', action='store_true')
    args = parser.parse_args()
    if not args.generate_only and os.environ.get('CONTAINER_RUN_GPU_BIM_CLEARANCE') != '1':
        print('SKIP: set CONTAINER_RUN_GPU_BIM_CLEARANCE=1 to run the clearance fixture.')
        return 77
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    if args.managed_output:
        output = Path(tempfile.mkdtemp(prefix='clearance-', dir=output))
    model, sequence = output / 'clearance.ifc', output / 'clearance.sequence.json'
    base, viewpoint = output / 'clearance.png', output / 'clearance.bcfv'
    write_model(model)
    source_hash = hashlib.sha256(model.read_bytes()).hexdigest()
    layers = output / 'show-clash-layer.bcfv'
    # Selecting a row in the editor also enables its clash layer. Exercise the
    # same visible view through the capture sequence's viewpoint input.
    layers.write_text(f'''<VisualizationInfo>
  <ContainerSnapshot MetresPerRendererUnit="0.5">
    <Camera PositionX="3" PositionY="4" PositionZ="9" RotationX="-16.62" RotationY="95.71"/>
    <Projection VerticalFieldOfView="40" AspectRatio="1.4705882352941178"/>
    <BimModelSource Sha256="{source_hash}" ByteSize="{model.stat().st_size}"/>
    <ViewpointPresentation><Layers ClashLayerVisible="true"/></ViewpointPresentation>
  </ContainerSnapshot>
</VisualizationInfo>
''', encoding='utf-8')
    write_sequence(sequence, viewpoint, layers)
    if args.generate_only:
        return 0
    renderer = args.renderer.resolve(strict=True)
    command = [str(renderer), '--model', str(model), '--import-scale', '2', '--hidden', '--validation',
               '--msaa', '1', '--no-taa', '--no-bloom', '--no-ray-query', '--no-ddgi',
               '--render-technique', 'deferred-raster', '--display-mode', 'lit', '--width', '1000', '--height', '680',
               '--camera-position', '3', '4', '9', '--camera-target', '2', '1', '-1', '--camera-fov', '40',
               '--sky', 'plain', '--fixed-dt', '.016666667', '--capture-sequence', str(sequence), '--screenshot', str(base)]
    (output / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    record_capture(command, renderer, output, output / 'clearance.log')
    assert hashlib.sha256(model.read_bytes()).hexdigest() == source_hash, model
    validate(output, base, viewpoint, source_hash)
    print(f'PASS metric clearance, contact, containment and BCF endpoint export ({output})')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
