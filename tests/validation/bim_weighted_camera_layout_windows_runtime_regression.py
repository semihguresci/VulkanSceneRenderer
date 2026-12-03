"""Verify indoor IFC camera layout planning against native Vulkan IDs and depth."""

import argparse
import itertools
import json
import math
from pathlib import Path
from shutil import copyfile
from tempfile import mkdtemp
from time import perf_counter

import numpy as np

import bim_outdoor_camera_coverage_windows_runtime_regression as outdoor
import bim_sensor_camera_runtime_regression as sensor


federation = outdoor.federation
FIXTURE = federation.REPO / 'tests/fixtures/robotics/live-inspection/inspection-room.ifc'
FLOOR = '0000000000000000000108'
REAR = '0000000000000000000138'
PIER = '0000000000000000000158'
PORTAL = '0000000000000000000168'
AMBER = '0000000000000000000188'
PANEL = '0000000000000000000198'
SIZE = (800, 600)
TINY_BUDGET = 2
LARGE_BUDGET = 3
MOUNT_TOLERANCE_METRES = 0.001


OBSERVE = r'''
    const auto point = [](glm::dvec3 value) { return ProbeJson::array({value.x, value.y, value.z}); };
    reply["bim"] = panel.bim;
    reply["weighted"] = state.recipe.bimLayout.has_value();
    reply["scenario"] = state.recipe.outdoor.has_value();
    reply["estimate"] = panel.estimatedCompute;
    reply["extent"] = {extent.width, extent.height};
    reply["elapsedSeconds"] = state.evaluationSeconds;
    reply["requirements"] = ProbeJson::array();
    if (const auto& layout = state.recipe.bimLayout) {
      reply["budget"] = layout->cameraBudget;
      for (const auto& rule : layout->targets)
        reply["requirements"].push_back({{"id", rule.instanceId}, {"weight", rule.weight},
            {"minimumPixelsPerMetre", rule.minimumPixelsPerMetre}, {"requiredViews", rule.requiredViews},
            {"requiredFraction", rule.requiredFraction}});
    }
    for (auto& target : reply["targets"]) {
      const auto id = target.at("id").get<uint32_t>();
      target["guid"] = state.bimTargetKeys.at(id - 1).second;
    }
    if (probeAction == "geometry" && bim) {
      reply["metresPerRendererUnit"] = bimViewpointMetresPerRendererUnit();
      std::map<std::string, std::array<glm::dvec3, 2>> bounds;
      for (const auto& draw : bim->opaqueDrawCommands()) {
        const auto metadata = bim->metadataForObject(draw.objectIndex);
        if (!metadata || metadata->guid.empty()) continue;
        const auto limit = std::numeric_limits<double>::infinity();
        auto& box = bounds.try_emplace(std::string(metadata->guid),
            std::array{glm::dvec3(limit), glm::dvec3(-limit)}).first->second;
        for (uint32_t triangle = 0; triangle < draw.indexCount / 3; ++triangle) {
          if (const auto face = bim->measurementSourceFace(draw.objectIndex, triangle)) {
            for (const auto position : face->worldPositions) {
              box[0] = glm::min(box[0], glm::dvec3(position));
              box[1] = glm::max(box[1], glm::dvec3(position));
            }
          }
        }
      }
      reply["bounds"] = ProbeJson::object();
      for (const auto& [guid, box] : bounds) reply["bounds"][guid] = {point(box[0]), point(box[1])};
    }
    reply["layout"] = {{"score", state.layout.score}, {"steps", ProbeJson::array()}, {"targets", ProbeJson::array()}};
    for (const auto& step : state.layout.steps)
      reply["layout"]["steps"].push_back({{"candidateIndex", step.candidateIndex}, {"gain", step.gain}});
    for (const auto& target : state.layout.targets)
      reply["layout"]["targets"].push_back({{"id", target.instanceId}, {"sampleCount", target.sampleCount},
          {"metSamples", target.metSamples}, {"blindSamples", target.blindSamples},
          {"unknownSamples", target.unknownSamples}});
    if (probeAction == "inspect") {
      for (size_t index = 0; index < state.recipe.candidates.size(); ++index) {
        const auto& candidate = state.recipe.candidates[index];
        auto& row = reply["candidates"][index];
        const auto& lens = candidate.settings;
        row["included"] = candidate.includedInLayout;
        row["intrinsics"] = {{"width", lens.width}, {"height", lens.height}, {"fx", lens.fx}, {"fy", lens.fy},
            {"cx", lens.cx}, {"cy", lens.cy}, {"nearMeters", lens.nearMeters}, {"farMeters", lens.farMeters}};
        row["worldFromCamera"] = ProbeJson::array();
        for (int column = 0; column < 4; ++column) {
          const auto axis = candidate.frame.worldFromCamera[column];
          row["worldFromCamera"].push_back({axis.x, axis.y, axis.z, axis.w});
        }
        row["evidence"] = ProbeJson::array();
        for (const auto& assessment : state.layoutEvidence.at(index)) {
          ProbeJson status = ProbeJson::array();
          for (const auto sample : assessment.samples) {
            using Sample = robotics::CameraLayoutSampleState;
            switch (sample) {
              case Sample::Covered: status.push_back("Covered"); break;
              case Sample::OutsideRange: status.push_back("OutsideRange"); break;
              case Sample::OutOfFrame: status.push_back("OutOfFrame"); break;
              case Sample::LowDensity: status.push_back("LowDensity"); break;
              case Sample::Occluded: status.push_back("Occluded"); break;
              case Sample::Unknown: status.push_back("Unknown"); break;
              case Sample::Disagrees: status.push_back("Disagrees"); break;
            }
          }
          row["evidence"].push_back({{"states", std::move(status)},
              {"predictedVisible", assessment.predictedVisible}, {"renderedVisible", assessment.renderedVisible},
              {"disagreements", assessment.disagreements}});
        }
      }
      reply["samples"] = ProbeJson::object();
      for (const auto& [id, samples] : state.layoutSamples) {
        auto& rows = reply["samples"][std::to_string(id)] = ProbeJson::array();
        for (const auto& sample : samples)
          rows.push_back({{"position", point(sample.position)}, {"normal", point(sample.unitNormal)}});
      }
    }
'''


def build_probe(build, work):
    source = outdoor.ACTION
    change = federation.replace_once
    source = change(source, 'probeAction != "snapshot"',
                    'probeAction != "snapshot" && probeAction != "geometry" && probeAction != "inspect"')
    source = change(source, 'if (probeAction == "evaluate") return ProbeKind::Evaluate;',
                    '''if (probeAction == "evaluate") return ProbeKind::Evaluate;
          if (probeAction == "weighted") return ProbeKind::SetWeightedLayout;
          if (probeAction == "requirement") return ProbeKind::EditTargetRequirement;
          if (probeAction == "candidate") return ProbeKind::SetCandidateIncluded;
          if (probeAction == "evaluate-all") return ProbeKind::EvaluateAll;
          if (probeAction == "calibration") return ProbeKind::EditCalibration;
          if (probeAction == "export-layout") return ProbeKind::ExportLayout;''')
    source = change(source, '        selectedAction = std::move(request);', '''
        request.weight = data.value("weight", 1.0);
        request.requiredViews = data.value("requiredViews", 1u);
        request.minimumPixelsPerMetre = data.value("minimumPixelsPerMetre", 0.0);
        request.requiredFraction = data.value("requiredFraction", 1.0);
        if (kind == ProbeKind::EditCalibration) {
          const auto& candidate = state.recipe.candidates.at(request.candidateIndex);
          request.name = data.at("name").get<std::string>();
          request.calibration = candidate.settings;
          request.calibration.fx *= data.value("zoom", 1.0);
          request.calibration.fy *= data.value("zoom", 1.0);
        }
        selectedAction = std::move(request);''')
    anchor = '    std::ofstream output("coverage-response-"'
    source = change(source, anchor, OBSERVE + anchor)
    return outdoor.build_probe(build, work, action_source=source)


def command(probe, action, **data):
    response = probe.command(action, **data)
    assert not response['failed'], response
    return response


def mount_room(geometry):
    bounds = {key: np.asarray(value, dtype=float) for key, value in geometry['bounds'].items()}
    for key in (FLOOR, REAR, PIER, PORTAL, AMBER, PANEL):
        assert bounds[key].shape == (2, 3) and np.isfinite(bounds[key]).all(), (key, bounds[key])
    centres = {key: value.mean(axis=0) for key, value in bounds.items()}
    units = 1.0 / geometry['metresPerRendererUnit']
    up = np.array([0.0, 1.0, 0.0])
    ahead = centres[REAR] - centres[PORTAL]
    ahead[1] = 0.0
    assert 4.0 < np.linalg.norm(ahead) / units < 4.7, ahead
    ahead /= np.linalg.norm(ahead)
    across = np.cross(up, ahead)
    floor = bounds[FLOOR][1][1]

    def at(point, forward, sideways, height):
        eye = point + units * (ahead * forward + across * sideways)
        eye[1] = floor + units * height
        return eye

    centre_target = (centres[AMBER] + centres[PANEL]) / 2.0
    small = [
        ('Behind portal pier', at(centres[PIER], -0.34, 0.0, 1.25), centres[AMBER]),
        ('Open central view', at(centres[PORTAL], 1.25, 0.0, 1.18), centre_target),
        ('Elevated side view', at(centres[PORTAL], 1.8, 0.83, 1.95), centre_target),
        ('Alternate lens at elevated mount', at(centres[PORTAL], 1.8, 0.83, 1.95), centre_target),
    ]
    uniform = [(f'Uniform row {index + 1}', at(centres[PORTAL], 0.7, offset, 1.38), centre_target)
               for index, offset in enumerate(np.linspace(-1.6, 1.6, 8))]
    return small, uniform


def add_cameras(editor, probe, mounts, offset=0):
    for index, (name, eye, aim) in enumerate(mounts, offset):
        dx, dy, dz = aim - eye
        editor.command('aim', eye=list(eye), yaw=math.degrees(math.atan2(-dz, dx)),
                       pitch=math.degrees(math.atan2(dy, math.hypot(dx, dz))))
        row = command(probe, 'add-camera')
        assert len(row['candidates']) == index + 1, row
        command(probe, 'calibration', candidateIndex=index, name=name,
                zoom=1.12 if name == 'Alternate lens at elevated mount' else 1.0)


def evaluate(probe):
    began = perf_counter()
    command(probe, 'evaluate-all')
    completed = probe.state('all eligible IFC cameras evaluated',
                            lambda state: state['canOptimize'] and not state['busy'])
    elapsed = perf_counter() - began
    assert completed['estimate'] and sum(completed['elapsedSeconds']) > 0.0, completed
    began = perf_counter()
    command(probe, 'optimize')
    selection = perf_counter() - began
    result = command(probe, 'inspect')
    assert math.isclose(sum(row['gain'] for row in result['layout']['steps']),
                        result['layout']['score'], abs_tol=1e-10), result['layout']
    assert len(result['layout']['targets']) == len(result['requirements']), result['layout']
    assert any('blind' in row for row in result['layoutRows']), result['layoutRows']
    return result, {'evaluationSeconds': elapsed, 'optimizerRoundTripSeconds': selection,
                    'reportedEvaluationSeconds': sum(completed['elapsedSeconds']),
                    'editorEstimate': completed['estimate']}


def selection(result):
    return tuple(step['candidateIndex'] for step in result['layout']['steps'])


def feasible(result, indexes):
    cameras = result['candidates']
    return (len(set(indexes)) == len(indexes) and all(cameras[i]['included'] for i in indexes)
            and all(math.dist(cameras[i]['worldFromCamera'][3][:3], cameras[j]['worldFromCamera'][3][:3])
                    > MOUNT_TOLERANCE_METRES for i, j in itertools.combinations(indexes, 2)))


def score(result, indexes):
    assert feasible(result, indexes), indexes
    total = 0.0
    for index, rule in enumerate(result['requirements']):
        count = len(result['samples'][str(rule['id'])])
        selected = [result['candidates'][camera]['evidence'][index]['states'] for camera in indexes]
        assert all(len(states) == count for states in selected), selected
        if count:
            credited = sum(min(rule['requiredViews'], sum(states[sample] == 'Covered' for states in selected))
                           for sample in range(count))
            total += rule['weight'] * credited / (count * rule['requiredViews'])
    return total


def compare_tiny(result):
    chosen = selection(result)
    assert len(chosen) == TINY_BUDGET and feasible(result, chosen), chosen
    possible = (indices for count in range(1, TINY_BUDGET + 1)
                for indices in itertools.combinations(range(len(result['candidates'])), count)
                if feasible(result, indices))
    exhaustive = max((score(result, indices), indices) for indices in possible)
    achieved = score(result, chosen)
    assert achieved > 0.0 and math.isclose(achieved, result['layout']['score'], abs_tol=1e-10), result['layout']
    assert math.isclose(achieved, exhaustive[0], abs_tol=1e-10), (chosen, achieved, exhaustive)
    assert any(row['blindSamples'] > 0 for row in result['layout']['targets']), result['layout']
    return {'chosenIndices': chosen, 'score': achieved,
            'exhaustiveIndices': exhaustive[1], 'exhaustiveScore': exhaustive[0],
            'targets': result['layout']['targets']}


def compare_uniform(result, uniform_indices):
    chosen = selection(result)
    assert len(chosen) == LARGE_BUDGET and feasible(result, chosen), chosen
    uniform = tuple(uniform_indices[round(index * (len(uniform_indices) - 1) / (len(chosen) - 1))]
                    for index in range(len(chosen)))
    achieved, baseline = score(result, chosen), score(result, uniform)
    assert math.isclose(achieved, result['layout']['score'], abs_tol=1e-10), result['layout']
    assert achieved > baseline > 0.0, (chosen, uniform, achieved, baseline)
    return {'chosenIndices': chosen, 'score': achieved, 'uniformIndices': uniform,
            'uniformScore': baseline, 'targets': result['layout']['targets']}


def model_sample_parity(result):
    totals = {'comparedSamples': 0, 'predictedVisible': 0, 'renderedVisible': 0, 'disagreements': 0}
    for candidate in result['candidates']:
        if not candidate['included']:
            continue
        for row in candidate['evidence']:
            covered, blocked, disagree = (row['states'].count(status)
                                          for status in ('Covered', 'Occluded', 'Disagrees'))
            assert (row['predictedVisible'], row['renderedVisible'], row['disagreements']) == (
                covered + disagree, covered, disagree), row
            totals['comparedSamples'] += covered + blocked + disagree
            for key in ('predictedVisible', 'renderedVisible', 'disagreements'):
                totals[key] += row[key]
    return totals


def projected_sample(sample, camera, extent):
    lens = camera['intrinsics']
    right, up, back, origin = np.asarray(camera['worldFromCamera'])[:, :3]
    axes = np.stack((right, up, -back))
    x, y, depth = axes @ (np.asarray(sample['position']) - origin)
    width, height = extent
    fx, cx = (lens[key] * width / lens['width'] for key in ('fx', 'cx'))
    fy, cy = (lens[key] * height / lens['height'] for key in ('fy', 'cy'))
    column, row = math.floor(cx + fx * x / depth), math.floor(cy - fy * y / depth)
    assert 0 <= column < width and 0 <= row < height, (row, column, sample, camera)
    normal = axes @ sample['normal']
    ray = np.array([(column + 0.5 - cx) / fx, (cy - row - 0.5) / fy, 1.0])
    plane_depth = ((x, y, depth) @ normal) / (ray @ normal)
    return row * width + column, plane_depth


def compare_gpu(result, candidate_index, pixels, objects):
    camera = result['candidates'][candidate_index]
    guids = {row['id']: row['guid'] for row in result['targets']}
    object_ids = {guid: [row['pickId'] for row in objects if row['guid'] == guid] for guid in guids.values()}
    evidence = {}
    for rule, assessment in zip(result['requirements'], camera['evidence'], strict=True):
        guid = guids[rule['id']]
        sample_rows = result['samples'][str(rule['id'])]
        target_ids = object_ids[guid]
        assert target_ids, (guid, objects)
        covered = occluded = disagrees = 0
        for sample, state in zip(sample_rows, assessment['states'], strict=True):
            if state not in {'Covered', 'Occluded', 'Disagrees'}:
                continue
            index, expected_depth = projected_sample(sample, camera, result['extent'])
            depth = pixels['depth'][index]
            depth_tolerance = max(0.0001, expected_depth * 0.00002)
            matched = pixels['object_id'][index] in target_ids and abs(depth - expected_depth) <= depth_tolerance
            blocked = depth > 0.0 and depth + depth_tolerance < expected_depth
            if state == 'Covered':
                assert matched and not blocked, (guid, index, state, depth, expected_depth)
                covered += 1
            elif state == 'Occluded':
                assert blocked, (guid, index, state, depth, expected_depth)
                occluded += 1
            else:
                assert not blocked and not matched, (guid, index, state, depth, expected_depth)
                disagrees += 1
        assert (assessment['predictedVisible'], assessment['renderedVisible'], assessment['disagreements']) == (
            covered + disagrees, covered, disagrees), assessment
        evidence[guid] = {'visibleIdPixels': int(np.isin(pixels['object_id'], target_ids).sum()),
                          'matchedSurfaceSamples': covered, 'occludedSurfaceSamples': occluded,
                          'disagreedSurfaceSamples': disagrees}
    return evidence


def check_export(renderer, work, model, exported, versioned_camera, pixels, objects):
    spec = json.loads(exported.read_bytes())
    assert (spec['schema'], spec['version']) == ('container.sensor-camera', 1), spec
    for name in ('intrinsics', 'worldFromCamera'):
        assert spec[name] == versioned_camera[name], spec
    destination = work / 'exported-camera-capture'
    sensor.capture(renderer, work, model, exported, destination, log_name='capture-exported-camera.log')
    frame = json.loads((destination / 'frame-00000000.json').read_bytes())
    assert frame['intrinsics'] == spec['intrinsics'] and frame['worldFromCamera'] == spec['worldFromCamera'], frame
    width, height = (spec['intrinsics'][key] for key in ('width', 'height'))
    assert width * height == pixels.size
    planes = sensor.read_exr(destination / 'frame-00000000.exr', width=width, height=height)
    rows = json.loads((destination / 'labels.json').read_bytes())['instances']
    instance_ids = np.asarray(planes['InstanceID']).ravel()
    axial_depth = np.asarray(planes['Z']).ravel()
    captured = {}
    for guid in (AMBER, PANEL):
        renderer_mask = np.isin(pixels['object_id'], [row['pickId'] for row in objects if row['guid'] == guid])
        capture_mask = np.isin(instance_ids, [row['instanceId'] for row in rows if row['guid'] == guid])
        union = renderer_mask | capture_mask
        intersection = renderer_mask & capture_mask
        assert intersection.any() and intersection.sum() / union.sum() >= 0.99, guid
        error = float(np.max(np.abs(axial_depth[intersection] - pixels['depth'][intersection])))
        assert error <= 0.002, (guid, error)
        captured[guid] = {'previewPixels': int(renderer_mask.sum()), 'capturePixels': int(capture_mask.sum()),
                          'intersectionPixels': int(intersection.sum()), 'maxAxialDepthErrorMetres': error}
    return {'specification': exported.relative_to(work).as_posix(), 'labelAndDepthComparison': captured}


def editor_settings(work, model):
    environment, flags = federation.editor_settings(work)
    for key, value in zip(('--width', '--height'), SIZE, strict=True):
        flags[flags.index(key) + 1] = str(value)
    flags[flags.index('--sky') + 1] = 'gradient'
    flags += ['--model', str(model), '--import-scale', '1', '--camera-fov', '57',
              '--sky-horizon', '0.32', '0.42', '0.56', '--sky-zenith', '0.10', '0.24', '0.50',
              '--sky-ground', '0.20', '0.20', '0.18', '--environment-intensity', '1.0',
              '--directional-direction', '0.6', '-0.8', '0.3', '--directional-intensity', '2.0']
    return environment, flags


def assert_clean_log(path):
    log = path.read_text(encoding='utf-8', errors='replace')
    assert not any(token in log for token in ('Validation Error:', 'SYNC-HAZARD', '[imgui-error]')), path


def exercise(renderer, probe_exe, work, expected_revision):
    model = work / FIXTURE.name
    copyfile(FIXTURE, model)
    recipe = work / 'weighted-room-layout.json'
    exported = work / 'chosen-cameras'
    settings = editor_settings(work, model)
    with federation.running_editor(probe_exe, work / 'editor', settings, expected_revision) as editor:
        build = editor.command('snapshot')['build']
        probe = outdoor.CoverageProbe(editor)
        ready = probe.state('weighted placement in a direct IFC model', lambda state: state['weighted'] and state['targets'])
        assert ready['bim'] and not ready['scenario'], ready
        targets = {row['guid']: row['id'] for row in ready['targets']}
        tiny_mounts, uniform_mounts = mount_room(command(probe, 'geometry'))
        for guid, weight, views, minimum, fraction in ((AMBER, 8.0, 2, 18.0, 0.75), (PANEL, 1.0, 1, 24.0, 0.4)):
            command(probe, 'target', instanceId=targets[guid])
            command(probe, 'requirement', instanceId=targets[guid], weight=weight, requiredViews=views,
                    minimumPixelsPerMetre=minimum, requiredFraction=fraction)
        add_cameras(editor, probe, tiny_mounts)
        command(probe, 'candidate', candidateIndex=3, enabled=False)
        command(probe, 'budget', cameraBudget=TINY_BUDGET)
        tiny, timing = evaluate(probe)
        tiny_report = {**compare_tiny(tiny), **timing, 'modelSampleParity': model_sample_parity(tiny)}
        assert any(row.startswith('Met ·') for row in tiny['layoutRows']), tiny['layoutRows']
        assert any(row.startswith('Unmet') for row in tiny['layoutRows']), tiny['layoutRows']
        screenshot = work / 'weighted-room-layout.png'
        command(probe, 'capture-review', path=str(screenshot))
        editor.wait('layout review capture', screenshot.is_file)
        opened_gpu = {}
        gpu_report = {}
        for index in range(3):
            pixels, objects = probe.rendered(index)
            opened_gpu[index] = (pixels, objects)
            gpu_report[index] = compare_gpu(tiny, index, pixels, objects)
        assert gpu_report[0][AMBER]['visibleIdPixels'] == 0, gpu_report[0]
        assert gpu_report[0][AMBER]['occludedSurfaceSamples'] > 0, gpu_report[0]
        assert gpu_report[1][AMBER]['matchedSurfaceSamples'] > 0 and gpu_report[1][AMBER]['visibleIdPixels'] > 100, gpu_report[1]
        tiny_report['nativeGpuComparison'] = gpu_report
        command(probe, 'export-layout', path=str(exported))
        chosen = selection(tiny)
        files = sorted(exported.glob('*.json'))
        assert [path.name for path in files] == [f'camera-{index + 1:03}.json' for index in range(len(chosen))]
        for selected, path in zip(chosen, files, strict=True):
            stored = json.loads(path.read_bytes())
            expected = tiny['candidates'][selected]
            assert stored['intrinsics'] == expected['intrinsics'] and stored['worldFromCamera'] == expected['worldFromCamera'], stored
        comparison_index = max(chosen, key=lambda index: min(gpu_report[index][guid]['visibleIdPixels']
                                                              for guid in (AMBER, PANEL)))
        preview = opened_gpu[comparison_index]
        comparison_spec = files[chosen.index(comparison_index)]
        command(probe, 'save', path=str(recipe))
        saved = json.loads(recipe.read_bytes())
        assert saved['version'] == 3 and saved['outdoor'] is None, saved
        assert saved['bimLayout']['source'] == {'path': model.name, 'fingerprint': federation.fingerprint(model)}, saved
        assert saved['bimLayout']['cameraBudget'] == TINY_BUDGET and not saved['candidates'][3]['includedInLayout'], saved
        assert saved['targetInstanceIds'] == sorted([targets[AMBER], targets[PANEL]]), saved
        assert saved['bimLayout']['targets'] == [
            {'instanceId': row['id'], **{key: value for key, value in row.items() if key != 'id'}}
            for row in tiny['requirements']], saved

        command(probe, 'overview')
        # The larger review uses the full room inventory and evaluates an
        # equally spaced row of mounts as an independent fixed-layout baseline.
        for guid in sorted(targets.keys() - {AMBER, PANEL}):
            command(probe, 'target', instanceId=targets[guid])
            command(probe, 'requirement', instanceId=targets[guid], weight=0.8, minimumPixelsPerMetre=12.0,
                    requiredFraction=0.55)
        command(probe, 'candidate', candidateIndex=3, enabled=True)
        add_cameras(editor, probe, uniform_mounts, offset=len(tiny_mounts))
        command(probe, 'budget', cameraBudget=LARGE_BUDGET)
        large, timing = evaluate(probe)
        indices = tuple(range(len(tiny_mounts), len(tiny_mounts) + len(uniform_mounts)))
        large_report = {**compare_uniform(large, indices), **timing,
                        'modelSampleParity': model_sample_parity(large),
                        'targetCount': len(large['requirements']), 'candidateCount': len(large['candidates'])}
    assert_clean_log(work / 'editor' / 'editor.log')

    # Reconnect the recipe from a separately opened, byte-identical IFC.
    relocated = work / 'relocated'
    relocated.mkdir()
    for path in (model, recipe):
        copyfile(path, relocated / path.name)
    with federation.running_editor(probe_exe, work / 'reopened', editor_settings(work, relocated / model.name),
                                   expected_revision) as editor:
        probe = outdoor.CoverageProbe(editor)
        probe.state('relocated IFC render', lambda state: state['weighted'] and state['targets'])
        command(probe, 'open', path=str(relocated / recipe.name))
        loaded = command(probe, 'inspect')
        assert loaded['budget'] == TINY_BUDGET and loaded['requirements'] == tiny['requirements'], loaded
        assert len(loaded['candidates']) == len(tiny['candidates']), loaded
        for current, reference in zip(loaded['candidates'], tiny['candidates'], strict=True):
            assert {name: current[name] for name in ('included', 'intrinsics', 'worldFromCamera')} == {
                name: reference[name] for name in ('included', 'intrinsics', 'worldFromCamera')}, current
        reloaded, _ = evaluate(probe)
        assert selection(reloaded) == chosen and math.isclose(
            reloaded['layout']['score'], tiny['layout']['score'], abs_tol=1e-10), reloaded['layout']
    assert_clean_log(work / 'reopened' / 'editor.log')

    evidence = {'build': build, 'inputIfc': model.name, 'viewport': SIZE, 'tinyOccludedRoom': tiny_report,
                'uniformLayoutComparison': large_report, 'reopenedRecipe': recipe.name,
                'selectionCapture': screenshot.name,
                'cliCameraCapture': check_export(renderer, work, model, comparison_spec,
                                                 tiny['candidates'][comparison_index], *preview)}
    (work / 'weighted-camera-layout-evidence.json').write_text(json.dumps(evidence, indent=2) + '\n', encoding='utf-8')
    print(f'PASS weighted IFC layout vs exhaustive and uniform, native visibility, reload and CLI capture: {work}',
          flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--probe-exe', type=Path)
    parser.add_argument('--expected-revision')
    args = parser.parse_args()
    build = args.build_dir.resolve(strict=True)
    renderer = (build / 'VulkanSceneRenderer.exe').resolve(strict=True)
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='bim-weighted-camera-layout-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(build, work)
    exercise(renderer, probe, work, args.expected_revision)


if __name__ == '__main__':
    main()
