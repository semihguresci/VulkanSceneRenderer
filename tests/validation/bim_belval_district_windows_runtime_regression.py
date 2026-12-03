"""Reopen the offline Belval site packages and verify measured district terrain."""

import argparse
import json
import math
from pathlib import Path
from shutil import copy2
from tempfile import mkdtemp

import numpy as np
import rasterio
from PIL import Image

import bim_ifc_federation_windows_runtime_regression as federation


SITE_FRAME = {'horizontalReference': 'EPSG:2169', 'verticalReference': 'EPSG:9895',
              'originMetres': [64131., 63317., 300.], 'projectXAngleDegrees': 0.}
DISTRICT_VIEW = ((1250., 1230., 1480.), (40., 4., 190.))
CAMPUS_VIEW = ((355., 236., 528.), (14., 13., -36.))
PHOTOMESH_VIEW = ((1500., 1400., 1690.), (30., 12., 175.))
SECTION_SAMPLES = [(0., 308.55), (15., 308.49), (30., 308.37), (45., 308.55), (60., 308.44)]


def build_probe(build, work):
    request, observation = federation.REQUEST, federation.OBSERVATION
    try:
        anchor = '        camera->setPosition({eye[0], eye[1], eye[2]});\n'
        federation.REQUEST = federation.replace_once(
            request, anchor,
            '        if (auto* perspective = dynamic_cast<container::scene::PerspectiveCamera*>(camera))\n'
            '          perspective->setNearFar(0.1f, 6000.0f);\n' + anchor)
        anchor = '    appendNeuralCaptureTelemetry(response);\n'
        federation.OBSERVATION = federation.replace_once(
            observation, anchor, anchor + '    response["referencePath"] = captureTelemetry().value("referencePath", Json::object());\n')
        return federation.build_probe(build, work)
    finally:
        federation.REQUEST, federation.OBSERVATION = request, observation


def read_json(path):
    return json.loads(path.read_bytes())


def stage_relocated(work, source):
    workspace = read_json(source)
    original = work / 'prepared'
    original.mkdir(parents=True)
    copy2(source, original / source.name)
    for row in workspace['sources'] + workspace['site']['layers']:
        relative = Path(row['path'])
        assert not relative.is_absolute() and '..' not in relative.parts, row
        dependency = source.parent / relative
        # Terrain and map layers have composite fingerprints that the native opener verifies.
        if row in workspace['sources']:
            assert row['fingerprint'] == federation.fingerprint(dependency), dependency
        target = original / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        copy2(dependency, target)
        if row.get('kind') == 'imagery':
            copy2(dependency.with_suffix('.pgw'), target.with_suffix('.pgw'))
    moved = work / 'relocated together'
    original.rename(moved)
    assert not original.exists()
    return moved / source.name, workspace


def section_evidence(editor, state):
    profile = state['siteSectionProfile']
    assert profile['lengthMetres'] == 60. and profile['terrainHeightQualified'], profile
    assert profile['verticalReference'] == 'EPSG:9895' and not profile['ifcHeightsQualified'], profile
    samples = []
    for station, height in SECTION_SAMPLES:
        result = editor.command('locate-site-section', revision=profile['revision'],
                                stationMetres=station, elevationMetres=height)['siteSectionProbe']
        federation.close_number(result['terrainElevationMetres'], height)
        samples.append({'stationMetres': station, 'terrainElevationMetres': result['terrainElevationMetres']})
    sill = next(index for index, line in enumerate(profile['ifc'])
                if 'Project-authored test sill' in line['occurrenceLabel']
                and abs(line['fromElevationMetres'] - 308.8) < 1e-5
                and abs(line['toElevationMetres'] - 308.8) < 1e-5
                and min(line['fromStationMetres'], line['toStationMetres']) <= 45.
                <= max(line['fromStationMetres'], line['toStationMetres']))
    result = editor.command('locate-site-section', revision=profile['revision'], stationMetres=45.,
                            elevationMetres=308.8, ifcSegment=sill)
    assert result['selected']['guid'] == '4000000000000000000127', result['selected']
    clearance = result['siteSectionProbe']['clearanceMetres']
    federation.close_number(clearance, .25, 1e-5)
    context_index, context = next((index, line) for index, line in enumerate(profile['ifc'])
                                  if 'ACT LoD2' in line['occurrenceLabel'])
    context_result = editor.command(
        'locate-site-section', revision=profile['revision'], ifcSegment=context_index,
        stationMetres=(context['fromStationMetres'] + context['toStationMetres']) / 2.,
        elevationMetres=(context['fromElevationMetres'] + context['toElevationMetres']) / 2.)['siteSectionProbe']
    assert context_result['clearanceMetres'] is None and 'no verified common' in context_result['verticalDiagnostic']
    return {'samples': samples, 'sillClearanceMetres': clearance,
            'contextClearanceMetres': None, 'contextDiagnostic': context_result['verticalDiagnostic']}


def tile_evidence(editor, state, saved, root):
    rows = {row['key']: row for row in state['terrainLayers']}
    assert len(rows) == len(state['terrainObjects']) == 5
    assert sorted(row['columnResolutionMetres'] for row in rows.values()) == [.5, 3., 3., 3., 3.]
    tiles = []
    for layer in saved['site']['layers']:
        if not layer['terrain']:
            continue
        path = root / layer['path']
        row = rows[layer['key']]
        assert row['status'] == 'Loaded' and not row['diagnostic'], row
        with rasterio.open(path) as source:
            assert source.crs.to_epsg() == 2169 and source.res == (
                row['columnResolutionMetres'], row['rowResolutionMetres'])
            samples = source.read(1, masked=True)
            assert (row['totalSamples'], row['validSamples']) == (samples.size, samples.count()), (path, row)
            centre = source.height // 2, source.width // 2
            coords = [float(value) for value in source.xy(*centre)]
            expected = float(samples[centre])
            pick = federation.locate_site_map(editor, coords)
            assert pick['elevationQualified'] and pick['imagePixel'] is not None, pick
            federation.close_number(pick['elevationMetres'], expected)
            tile = {'file': path.name, 'centralEastNorthMetres': coords, 'sourceMetres': expected,
                    'rendererMetres': pick['elevationMetres'], 'totalSamples': row['totalSamples'],
                    'validSamples': row['validSamples']}
            missing = np.argwhere(np.ma.getmaskarray(samples))
            if len(missing):
                coords = [float(value) for value in source.xy(*missing[len(missing) // 2])]
                pick = federation.locate_site_map(editor, coords)
                assert not pick['elevationQualified'] and pick['elevationMetres'] is None, pick
                assert pick['terrainStatus'] == 'Elevation NoData', pick
                tile['noDataWitnessEastNorthMetres'] = coords
            tiles.append(tile)
    assert sum('noDataWitnessEastNorthMetres' in tile for tile in tiles) == 1, tiles
    return tiles


def capture(editor, path, view, expected_technique, path_samples=None):
    eye, target = view
    x, y, z = (end - start for start, end in zip(eye, target, strict=True))
    editor.command('aim', eye=eye, yaw=math.degrees(math.atan2(-z, x)),
                   pitch=math.degrees(math.atan2(y, math.hypot(x, z))))
    if path_samples:
        editor.state('settled district path tracing', lambda state:
                     state['referencePath'].get('attemptedSamples', 0) >= path_samples)
    editor.command('screenshot', path=str(path))
    federation.wait_for_png(editor, path)
    metadata_file = path.with_suffix('.png.capture.json')
    def complete_metadata():
        try:
            return read_json(metadata_file)
        except (OSError, json.JSONDecodeError):
            return None

    metadata = editor.wait(metadata_file.name, complete_metadata)
    if expected_technique:
        assert metadata['bim']['technique'] == expected_technique, metadata
    if path_samples:
        evidence = metadata['referencePath']
        assert evidence['sampleLimitReached'] and evidence['attemptedSamplesPerPixel'] == path_samples, evidence
        assert not evidence['hasDiagnostics'] and evidence['unsupportedSamples'] == evidence['rejectedSamples'] == 0, evidence
    with Image.open(path) as image:
        assert image.size == (1280, 900), image.size
        pixels = np.asarray(image.convert('RGB'))
        assert np.unique(pixels.reshape(-1, 3), axis=0).shape[0] > 1000, path
        assert np.mean((pixels[..., 0] > 244) & (pixels[..., 1] < 15) & (pixels[..., 2] > 244)) < .001, path
    return {'image': path.name, 'metadata': metadata_file.name}


def run(probe, work, district, photomesh, revision, path_trace):
    parcel = federation.REPO / 'examples/belval/belval-entrance.vsrfederation'
    small, _ = stage_relocated(work / 'entrance', parcel)
    wide, district_workspace = stage_relocated(work / 'district', district)
    env, flags = federation.editor_settings(work)
    flags += ['--model', '', '--background-color', '.46', '.54', '.64', '--sky-horizon', '.59', '.66', '.74',
              '--exposure', '.92', '--tone-map', 'neutral', '--environment-intensity', '.76',
              '--directional-intensity', '1.4', '--camera-fov', '44']
    with federation.running_editor(probe, work / 'editor-entrance', (env, flags), revision) as editor:
        opened = federation.wait_operation(editor, 'open', path=str(small))
        assert opened['site']['frame'] == SITE_FRAME and len(opened['objects']) == 42
        entrance = section_evidence(editor, opened)
    district_flags = flags.copy()
    technique = 'deferred-raster'
    if path_trace:
        technique = 'path-tracing'
        district_flags[district_flags.index('--render-technique') + 1] = technique
        district_flags.remove('--no-ray-query')
        district_flags += ['--ddgi-surface-memory-mb', '512', '--path-spp', '2', '--path-samples', '32',
                           '--path-bounces', '2', '--path-seed', '23']
    with federation.running_editor(probe, work / 'editor-district', (env, district_flags), revision) as editor:
        opened = federation.wait_operation(editor, 'open', path=str(wide))
        assert opened['site']['frame'] == SITE_FRAME and len(opened['objects']) == 817
        assert opened['siteMap']['draped'] and len(opened['siteMap']['layers']) == 1
        for row in opened['sources'] + opened['site']['layers']:
            assert Path(row['path']).is_relative_to(wide.parent), row
        tiles = tile_evidence(editor, opened, district_workspace, wide.parent)
        section = section_evidence(editor, opened)
        assert section['samples'] == entrance['samples'], (section, entrance)
        views = [('district-overview', DISTRICT_VIEW), ('campus-in-district', CAMPUS_VIEW)]
        captures = [capture(editor, work / f'{name}.png', view, technique, 32 if path_trace else None)
                    for name, view in views]
    if photomesh:
        flags[flags.index('--model') + 1] = str(photomesh)
        with federation.running_editor(probe, work / 'editor-photomesh', (env, flags), revision) as editor:
            captures.append(capture(editor, work / 'district-aerial-photomesh.png', PHOTOMESH_VIEW, None))
    return {'build': opened['build'], 'siteFrame': SITE_FRAME, 'ifcOccurrences': len(opened['objects']),
            'drapedOrthophoto': True, 'entrance': entrance, 'districtSection': section, 'terrain': tiles,
            'captures': captures}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', required=True, type=Path)
    parser.add_argument('--workspace', required=True, type=Path, help='Belval campus-and-district .vsrfederation')
    parser.add_argument('--output-dir', required=True, type=Path)
    parser.add_argument('--expected-revision', required=True)
    parser.add_argument('--probe-exe', type=Path)
    parser.add_argument('--photomesh', type=Path, help='Capture the standalone Belval district GLB')
    parser.add_argument('--path-trace', action='store_true', help='Render district views with 32 path samples')
    args = parser.parse_args()
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='belval-district-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    probe = args.probe_exe or build_probe(args.build_dir.resolve(strict=True), work)
    report = run(probe.resolve(strict=True), work, args.workspace.resolve(strict=True),
                 args.photomesh.resolve(strict=True) if args.photomesh else None, args.expected_revision, args.path_trace)
    (work / 'district-replay.json').write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f'Verified {report["ifcOccurrences"]} IFC occurrences and {len(report["terrain"])} terrain tiles', flush=True)


if __name__ == '__main__':
    main()
