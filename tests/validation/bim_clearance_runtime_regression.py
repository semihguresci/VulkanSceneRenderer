"""Verify metric clearance and BCF witnesses through the Vulkan IFC workflow."""

import argparse
import hashlib
from itertools import product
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


def write_layer_view(path, model, source_hash, metres_per_unit=0.5):
    # Selecting a row in the editor also enables its clash layer. Exercise the
    # same visible view through the capture sequence's viewpoint input.
    path.write_text(f'''<VisualizationInfo>
  <ContainerSnapshot MetresPerRendererUnit="{metres_per_unit}">
    <Camera PositionX="3" PositionY="4" PositionZ="9" RotationX="-16.62" RotationY="95.71"/>
    <Projection VerticalFieldOfView="40" AspectRatio="1.4705882352941178"/>
    <BimModelSource Sha256="{source_hash}" ByteSize="{model.stat().st_size}"/>
    <ViewpointPresentation><Layers ClashLayerVisible="true"/></ViewpointPresentation>
  </ContainerSnapshot>
</VisualizationInfo>
''', encoding='utf-8')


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
    return cyan


def read_gap_viewpoint(viewpoint):
    root = ET.parse(viewpoint).getroot()
    selected = sorted(part.attrib['IfcGuid'] for part in root.findall('./Components/Selection/Component'))
    assert selected == [guid(1), guid(2)], selected
    xs = [float(root.findtext(f'./Lines/Line/{side}Point/X')) for side in ('Start', 'End')]
    assert all(math.isclose(actual, expected, abs_tol=1e-6) for actual, expected in zip(xs, (1., 1.075), strict=True)), xs
    companion = ET.parse(f'{viewpoint}.container.xml').getroot()
    assert companion.attrib['VisualizationSha256'] == hashlib.sha256(viewpoint.read_bytes()).hexdigest()
    return root, xs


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

    _, xs = read_gap_viewpoint(viewpoint)
    save_json(output / 'clearance-proof.json', {'fixtureSha256': source_hash, 'importScale': 2, 'witnesses': witnesses,
                                             'exactLimitMeets': True, 'bcfWitnessMetreX': xs})


def clearance_command(renderer, model, sequence, base, technique, camera=None):
    models = ['--model', str(model), '--import-scale', '2']
    if camera is not None:
        models = ['--model', str(camera), '--import-scale', '1', '--bim-model', str(model), '--bim-import-scale', '2']
    return [str(renderer), *models, '--hidden', '--validation', '--msaa', '1', '--no-taa', '--no-bloom',
            '--no-ray-query', '--no-ddgi', '--render-technique', technique, '--display-mode', 'lit',
            '--width', '1000', '--height', '680', '--camera-position', '3', '4', '9',
            '--camera-target', '2', '1', '-1', '--camera-fov', '40', '--sky', 'plain', '--fixed-dt', '.016666667',
            '--capture-sequence', str(sequence), '--screenshot', str(base)]


def projected_points(camera, points):
    columns = camera['unjitteredViewProjColumns']
    projected = []
    for point in points:
        clip = [sum(column[row] * value for column, value in zip(columns, [*point, 1.], strict=True)) for row in range(4)]
        assert clip[3] > 0., clip
        projected.append([clip[0] / clip[3], clip[1] / clip[3]])
    return projected


def verify_focused_gap_viewpoint(path, state, gap):
    root, _ = read_gap_viewpoint(path)

    def vector(tag):
        return [float(root.findtext(f'{tag}/{axis}')) for axis in 'XYZ']

    def bcf_axes(position):
        x, y, z = position
        return [x * .5, -z * .5, y * .5]

    origin = vector('PerspectiveCamera/CameraViewPoint')
    direction = vector('PerspectiveCamera/CameraDirection')
    assert math.dist(origin, bcf_axes(state['camera']['position'])) < 1e-5, origin
    assert math.isclose(math.hypot(*direction), 1., abs_tol=1e-6), direction
    toward_pair = [a - b for a, b in zip(bcf_axes([2.075, 1., -1.]), origin, strict=True)]
    alignment = sum(a * b for a, b in zip(direction, toward_pair, strict=True)) / math.hypot(*toward_pair)
    assert alignment > .999, f'BCF does not point toward the center of the selected pair: {path}'
    for side, field in (('Start', 'firstPoint'), ('End', 'secondPoint')):
        assert math.dist(vector(f'Lines/Line/{side}Point'), bcf_axes(gap[field])) < 1e-6, path
    return {'path': str(path), 'position': origin, 'direction': direction, 'pairCenterAlignment': alignment}


def run_authored_camera(renderer, output, technique, *, generate_only):
    from bim_bcf_section_viewpoint_runtime_regression import write_authored_camera

    output.mkdir()
    model, camera, layers = (output / name for name in ('clearance.ifc', 'authored.gltf', 'show-clash-layer.bcfv'))
    write_model(model)
    write_authored_camera(camera)
    source_hash = hashlib.sha256(model.read_bytes()).hexdigest()
    camera_hash = hashlib.sha256(camera.read_bytes()).hexdigest()
    write_layer_view(layers, model, source_hash)
    focused, control = output / 'focused.bcfv', output / 'viewport-control.bcfv'
    sequence, image = output / 'sequence.json', output / 'clearance.png'
    samples = {4: 'authored-before', 8: 'focused', 13: 'viewport-control'}
    select = {'bimClash': {'action': 'select', 'result': 0}}
    save_json(sequence, {'schemaVersion': 1, 'frames': max(samples), 'sampleFrames': list(samples), 'events': [
        {'frame': 1, 'bimViewpoint': {'action': 'import', 'path': str(layers)}, 'bimClash': {
            'action': 'start', 'guidsA': [guid(1)], 'guidsB': [guid(2)], 'minimumClearanceMeters': .1, 'wait': True}},
        {'frame': 2, 'cameraSelection': {'sourceNode': 1}},
        {'frame': 5, **select},
        {'frame': 6, 'bimClash': {'action': 'export', 'path': str(focused)}},
        {'frame': 9, 'cameraSelection': {'viewport': True}},
        {'frame': 10, **select},
        {'frame': 11, 'bimClash': {'action': 'export', 'path': str(control)}},
    ]})
    if generate_only:
        return
    command = clearance_command(renderer, model, sequence, image, technique, camera)
    save_json(output / 'command.json', command)
    (output / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    record_capture(command, renderer, output, output / 'clearance.log')
    assert hashlib.sha256(model.read_bytes()).hexdigest() == source_hash, model
    assert hashlib.sha256(camera.read_bytes()).hexdigest() == camera_hash, camera

    report = {'technique': technique, 'fixtureSha256': source_hash, 'cameraSha256': camera_hash,
              'rendererSha256': hashlib.sha256(renderer.read_bytes()).hexdigest(), 'phases': {}}
    phases = {}
    corners = tuple(product((0., 4.15), (0., 2.), (-2., 0.)))
    for frame, label in samples.items():
        png = image if frame == max(samples) else image.with_name(f'{image.stem}.frame-{frame:04d}{image.suffix}')
        state = json.loads(png.with_suffix('.telemetry.json').read_bytes())
        metadata = json.loads(Path(f'{png}.capture.json').read_bytes())
        assert state['validationEnabled'] and state['technique'] == technique and metadata['includesUi'], png
        assert Path(state['scene']['auxiliary']).resolve() == model and Path(state['scene']['primary']).resolve() == camera, png
        clash = state['bimClash']
        pair, = clash['pairs']
        assert clash['status'] == 'complete' and clash['candidatePairs'] == 1, clash
        assert sorted(pair['objects']) == [guid(1), guid(2)], pair
        gap = pair['clearance']
        assert gap['relation'] == 'Gap' and math.isclose(gap['distanceMeters'], .075, abs_tol=1e-6), gap
        assert math.isclose(math.dist(gap['firstPoint'], gap['secondPoint']), .15, abs_tol=2e-6), gap
        authored = state['gltfCameraAuthoring']
        assert not authored['truncated'] and len(authored['authored']) == 1, authored
        inventory = {key: authored[key] for key in ('asset', 'revision', 'publications', 'authored', 'evaluated', 'rests', 'cameras')}
        phases[label] = (png, state, gap)
        report['phases'][label] = {'image': str(png), 'build': metadata['build'], 'camera': state['camera'],
                                   'sourceCamera': state['gltfAnimation']['selectedCameraNode'], 'cameraInventory': inventory,
                                   'selection': state['gui']['selectedBimObjectIndex'], 'clash': clash,
                                   'projectedBounds': projected_points(state['camera'], corners),
                                   'projectedGap': projected_points(state['camera'], [gap['firstPoint'], gap['secondPoint']])}
    result = output / 'clearance-authored-proof.json'
    save_json(result, report)
    before = report['phases']['authored-before']
    assert before['sourceCamera'] == 1 and before['camera']['position'] == [100., 0., 8.], before
    assert before['clash']['selected'] is None and before['selection'] == -1, before
    assert all(abs(x) > 1 for x, _ in before['projectedBounds']), before
    for label, viewpoint in (('focused', focused), ('viewport-control', control)):
        png, state, gap = phases[label]
        witness = report['phases'][label]
        assert witness['sourceCamera'] == -1, f'Selecting the clearance result left the authored camera active: {png}'
        assert witness['cameraInventory'] == before['cameraInventory'], 'Clearance focus changed the source camera'
        assert witness['clash']['selected'] == 0 and witness['selection'] == witness['clash']['pairs'][0]['objectIndices'][0], witness
        assert all(abs(x) < 1 and abs(y) < 1 for x, y in (*witness['projectedBounds'], *witness['projectedGap'])), witness
        witness['cyanGapPixels'] = check_witness_overlay(png, state, gap)
        witness['bcf'] = verify_focused_gap_viewpoint(viewpoint, state, gap)
    assert report['phases']['focused']['camera'] == report['phases']['viewport-control']['camera'], 'Focused camera differs from viewport control'
    save_json(result, report)
    print(f'PASS {technique} clearance focus from an authored camera ({result})', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--renderer', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--generate-only', action='store_true')
    parser.add_argument('--managed-output', action='store_true')
    parser.add_argument('--authored-camera', action='store_true', help='Verify clearance focus from a selected glTF camera in both raster engines')
    args = parser.parse_args()
    if not args.generate_only and os.environ.get('CONTAINER_RUN_GPU_BIM_CLEARANCE') != '1':
        print('SKIP: set CONTAINER_RUN_GPU_BIM_CLEARANCE=1 to run the clearance fixture.')
        return 77
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    if args.managed_output:
        output = Path(tempfile.mkdtemp(prefix='clearance-', dir=output))
    if args.authored_camera:
        renderer = args.renderer.resolve(strict=not args.generate_only)
        for technique in ('forward-raster', 'deferred-raster'):
            run_authored_camera(renderer, output / technique, technique, generate_only=args.generate_only)
        return 0
    model, sequence = output / 'clearance.ifc', output / 'clearance.sequence.json'
    base, viewpoint = output / 'clearance.png', output / 'clearance.bcfv'
    write_model(model)
    source_hash = hashlib.sha256(model.read_bytes()).hexdigest()
    layers = output / 'show-clash-layer.bcfv'
    write_layer_view(layers, model, source_hash)
    write_sequence(sequence, viewpoint, layers)
    if args.generate_only:
        return 0
    renderer = args.renderer.resolve(strict=True)
    command = clearance_command(renderer, model, sequence, base, 'deferred-raster')
    (output / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    record_capture(command, renderer, output, output / 'clearance.log')
    assert hashlib.sha256(model.read_bytes()).hexdigest() == source_hash, model
    validate(output, base, viewpoint, source_hash)
    print(f'PASS metric clearance, contact, containment and BCF endpoint export ({output})')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
