"""Verify a moved IFC/glTF review survives relink, interruption, recovery and reopen."""

import argparse
from datetime import datetime, timezone
from hashlib import sha256
import json
import math
import os
from pathlib import Path
import re
import shutil
import subprocess
from xml.etree import ElementTree

from keyboard_review_windows_runtime_regression import (
    Editor as KeyboardEditor, compile_copy, replace_once, split_windows_tool,
)


REPO = Path(__file__).resolve().parents[2]
FIXTURES = REPO / 'tests/fixtures/measurement'
GUID = '2AAAAAAAAAAAAAAAAAAAAA'
SECTION = {'enabled': True, 'normal': [0.0, 1.0, 0.0], 'offset': -0.5}
CAMERA = [4.0, 1.0, 10.0]
PROBE_HEADER = Path(__file__).with_name('windows_review_project_probe.h')

# Run only inside the native editor's project request dispatch. The fixture
# projects world-space points onto the same surface-pick path as the viewport.
PROJECT_HOOK = r'''
  static unsigned sequence = 1;
  std::ifstream probeInput("project-request-" + std::to_string(sequence) + ".json");
  std::optional<ui::ReviewProjectRequest> projectRequest;
  std::string action, error;
  if (probeInput) {
    const auto probe = nlohmann::json::parse(probeInput);
    action = probe.at("action").get<std::string>();
    try {
      using ProjectCommand = ui::ReviewProjectCommand;
      using RecoveryCommand = ui::ReviewRecoveryCommand;
      if (action == "pick-measurement") {
        const auto ext = svc_.swapChainManager.extent();
        for (const auto& coordinates : probe.at("positions")) {
          const auto values = coordinates.get<std::array<double, 3>>();
          const auto projected = ProjectMeasurementPoint(glm::dmat4(buffers_.cameraData.viewProj),
              glm::dvec2(ext.width, ext.height), glm::dvec3(values[0], values[1], values[2]));
          if (!projected) throw std::runtime_error("Test endpoint is outside the viewport");
          updateMeasurementAtCursor(projected->screenPixels.x, projected->screenPixels.y, true);
        }
        if (!gui.finishMeasurement()) throw std::runtime_error("Test could not finish the measurement");
        auto records = gui.measurementAnnotations();
        auto& measurement = records.back();
        measurement.name = probe.at("name").get<std::string>();
        measurement.displayUnit = probe.at("millimeters").get<bool>()
            ? util::ReviewMeasurementDisplayUnit::Millimeters : util::ReviewMeasurementDisplayUnit::Centimeters;
        gui.restoreMeasurementAnnotations(records);
      } else if (action == "section") {
        auto view = currentViewpointSnapshot();
        if (!view.presentation) throw std::runtime_error("No section controls in this viewport");
        view.presentation->sectionPlane.enabled = true;
        view.presentation->sectionPlane.normal = {0.0f, 1.0f, 0.0f};
        view.presentation->sectionPlane.offset = -0.5f;
        if (!restoreViewpointSnapshot(view)) throw std::runtime_error("Test section could not be applied");
        const auto guid = probe.at("guid").get<std::string>();
        const auto elements = subs_.bimManager->elementMetadata();
        const auto selected = std::ranges::find_if(elements, [&](const auto& element) { return element.guid == guid; });
        if (selected == elements.end()) throw std::runtime_error("Test IFC selection is unavailable");
        selectBimObject((*selected).objectIndex);
      } else if (action == "save" || action == "inspect-relink" || action == "confirm-relink") {
        const auto command = action == "save" ? ProjectCommand::Save : action == "inspect-relink"
            ? ProjectCommand::InspectRelink : ProjectCommand::ConfirmRelink;
        projectRequest = ui::ReviewProjectRequest{command, probe.at("path").get<std::string>(),
                                                  probe.value("sourceKey", std::string{})};
      } else if (action == "rename") {
        auto records = gui.measurementAnnotations();
        if (records.empty()) throw std::runtime_error("Test annotation is unavailable");
        records.front().name = probe.at("name").get<std::string>();
        gui.restoreMeasurementAnnotations(records);
      } else if (action == "checkpoint") {
        updateReviewRecovery(true);
      } else if (action == "inspect-recovery" || action == "recover") {
        const auto command = action == "inspect-recovery" ? RecoveryCommand::Inspect : RecoveryCommand::Recover;
        review_project_test::recoveryRequest = ui::ReviewRecoveryRequest{command, probe.at("candidate").get<std::string>()};
      } else if (action == "close") {
        glfwSetWindowShouldClose(svc_.nativeWindow, GLFW_TRUE);
      } else if (action != "snapshot") {
        throw std::runtime_error("Unknown test project action");
      }
    } catch (const std::exception& exception) {
      error = exception.what();
    }
  }
  const auto reply = [&]() noexcept {
    if (action.empty()) return;
    try {
      nlohmann::json response{{"action", action}, {"error", error}, {"loading", modelLoadPending()},
                              {"primary", activePrimaryModelPath_}, {"bim", activeAuxiliaryModelPath_}};
      appendReviewProjectTelemetry(response);
      if (reviewProject_) {
        response["diagnostic"] = reviewProject_->diagnostic;
        if (reviewProject_->relink && reviewProject_->relink->match == ui::ReviewProjectRelinkMatch::Identical)
          response["identicalRelink"] = true;
      }
      std::ofstream output("project-response-" + std::to_string(sequence++) + ".json", std::ios::binary);
      output << response.dump() << '\n';
    } catch (...) {
      // The driver reports a missing receipt with the editor log.
    }
  };
  struct ReplyOnReturn {
    const decltype(reply)& callback;
    ~ReplyOnReturn() { callback(); }
  } replyOnReturn{reply};
'''

# Stop only the private writer, after the descriptor temp file is flushed and
# closed and just before the production atomic publication step.
CRASH_BARRIER = r'''
    wchar_t crash[2]{};
    if (publication == AtomicFilePublication::CreateNew && path.filename() == L"checkpoint-2.json" &&
        GetEnvironmentVariableW(L"VSR_TEST_INTERRUPT_REVIEW", crash, 2) == 1 && crash[0] == L'1') {
      {
        std::ofstream receipt("interrupted-checkpoint.txt", std::ios::binary);
        const auto descriptor = path.generic_u8string();
        const auto staged = temporary.generic_u8string();
        receipt << GetCurrentProcessId() << '\n';
        receipt.write(reinterpret_cast<const char*>(descriptor.data()), descriptor.size());
        receipt << '\n';
        receipt.write(reinterpret_cast<const char*>(staged.data()), staged.size());
        receipt << '\n';
        receipt.flush();
        if (!receipt) throw std::runtime_error("Could not record recovery publication barrier");
      }
      Sleep(INFINITE);
    }
'''


def release_ninja(build):
    cache = (build / 'CMakeCache.txt').read_text(encoding='utf-8')
    if 'CMAKE_BUILD_TYPE:STRING=Release' not in cache:
        raise RuntimeError('This check requires a Ninja Release build')
    return re.search(r'^CMAKE_MAKE_PROGRAM:FILEPATH=(.+)$', cache, re.M)[1]


def compile_project_probe(ninja, build, work, hook=PROJECT_HOOK, extra_header=None):
    project = REPO / 'src/renderer/core/RendererFrontendReviewProject.cpp'
    target = 'src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/'
    include = '#include "' + PROBE_HEADER.as_posix() + '"\n'
    if extra_header is not None:
        include += '#include "' + extra_header.as_posix() + '"\n'
    project_text = include + \
        '#include "Container/renderer/bim/BimMeasurementSnapping.h"\n' + \
        '#include <fstream>\n#include <GLFW/glfw3.h>\n' + project.read_text(encoding='utf-8')
    project_text = replace_once(project_text, '  processReviewRecoveryUi();',
                                hook + '  processReviewRecoveryUi();')
    project_text = replace_once(project_text, '  const auto request = gui.consumeReviewProjectRequest();',
        '  const auto request = projectRequest ? std::move(projectRequest) : gui.consumeReviewProjectRequest();')
    return compile_copy(ninja, build, work, project, project_text, target + project.name + '.obj')


def build_probe(build, work):
    ninja = release_ninja(build)
    recovery = REPO / 'src/renderer/core/RendererFrontendReviewRecovery.cpp'
    store = REPO / 'src/utility/ReviewProjectRecovery.cpp'
    target = 'src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/'
    include = '#include "' + PROBE_HEADER.as_posix() + '"\n'
    recovery_text = replace_once(include + recovery.read_text(encoding='utf-8'),
        '    if (const auto request = gui.consumeReviewRecoveryRequest()) {',
        '    auto request = std::exchange(review_project_test::recoveryRequest, std::nullopt);\n'
        '    if (!request) request = gui.consumeReviewRecoveryRequest();\n    if (request) {')
    atomic = (REPO / 'include/Container/utility/AtomicFile.h').read_text(encoding='utf-8')
    # The string convenience wrapper delegates to the streaming writer. Keep both
    # private so only recovery descriptor writes hit the interruption barrier.
    start = atomic.rindex('template <', 0, atomic.index('inline void streamFileAtomically('))
    function = atomic[start:atomic.index('} // namespace container::util')]
    function = replace_once(function, 'inline void streamFileAtomically(', 'inline void streamTestDescriptor(')
    function = replace_once(function, '  streamFileAtomically(path,', '  streamTestDescriptor(path,')
    function = replace_once(function, 'inline void writeFileAtomically(', 'inline void publishTestDescriptor(')
    boundary = '    file = INVALID_HANDLE_VALUE;\n    if (publication == AtomicFilePublication::CreateNew) {'
    function = replace_once(function, boundary, '    file = INVALID_HANDLE_VALUE;\n' + CRASH_BARRIER +
                             '    if (publication == AtomicFilePublication::CreateNew) {')
    store_text = replace_once(store.read_text(encoding='utf-8'), 'writeFileAtomically(descriptorPath,',
                              'publishTestDescriptor(descriptorPath,')
    store_text = ('#include "Container/utility/AtomicFile.h"\n#include <fstream>\nnamespace container::util {\n' +
                  function + '}\n' + store_text)
    objects = [compile_project_probe(ninja, build, work)]
    objects.extend(compile_copy(ninja, build, work, path, text, object_target) for path, text, object_target in (
        (recovery, recovery_text, target + recovery.name + '.obj'),
        (store, store_text, 'src/CMakeFiles/VulkanSceneRenderer_review_project.dir/utility/' + store.name + '.obj'),
    ))
    return link_probe(ninja, build, work, objects)


def link_probe(ninja, build, work, objects):
    rule = 'CXX_EXECUTABLE_LINKER__VulkanSceneRenderer_Release'
    commands = json.loads(subprocess.check_output([ninja, '-t', 'compdb', '-x', rule], cwd=build, text=True))
    command = next(row['command'] for row in commands if row['output'] == 'VulkanSceneRenderer.exe')
    linker, flags = split_windows_tool(command.split(' -- ', 1)[1])
    flags = flags.split(' && ', 1)[0]
    exe = build / f'VulkanSceneRenderer-{work.name}.exe'
    for switch, path in {'out': exe, 'pdb': work / 'project-review.pdb', 'implib': work / 'project-review.lib'}.items():
        flags, count = re.subn(rf'/{switch}:(?:"[^"]*"|\S+)', lambda _: f'/{switch}:"{path}"', flags, flags=re.I)
        if count != 1:
            raise RuntimeError(f'Unexpected /{switch} setting in Release link command')
    response = work / 'link.rsp'
    inputs = ' '.join(f'"{obj}"' for obj in objects)
    response.write_text(f'{inputs} {flags} /MANIFEST:EMBED\n', encoding='utf-8')
    subprocess.run([linker, '@' + str(response)], check=True, cwd=build)
    return exe


class ReviewEditor(KeyboardEditor):
    def __init__(self, exe, work, environment, options, interrupt=False):
        self.work = work
        self.work.mkdir()
        self.sequence = 0
        self.log = work / 'editor.log'
        environment = {**environment, 'VSR_TEST_INTERRUPT_REVIEW': '1' if interrupt else '0'}
        with self.log.open('wb') as output:
            self.process = subprocess.Popen([str(exe), *options], cwd=work, env=environment,
                                            stdout=output, stderr=subprocess.STDOUT)

    def issue(self, action, **fields):
        self.sequence += 1
        request = self.work / f'project-request-{self.sequence}.json'
        temporary = request.with_suffix('.tmp')
        temporary.write_text(json.dumps({'action': action, **fields}), encoding='utf-8')
        temporary.replace(request)
        return self.work / f'project-response-{self.sequence}.json'

    def command(self, action, **fields):
        response = self.issue(action, **fields)

        def read():
            try:
                content = response.read_bytes()
                return json.loads(content) if content.endswith(b'\n') else None
            except (OSError, json.JSONDecodeError):
                return None

        result = self.wait(action, read)
        assert result['action'] == action and not result['error'], result
        return result

    def state(self, label, accept):
        def sample():
            result = self.command('snapshot')
            return result if accept(result) else None
        return self.wait(label, sample)


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def manifest(path):
    return json.loads(path.read_bytes())


def sources(report):
    return {source['key']: source for source in report['sources']}


def measurements(report):
    return {item['name']: item for item in report['measurements']}


def make_fixtures(bundle):
    bundle.mkdir()
    primary, bim = bundle / 'model.gltf', bundle / 'structure.ifc'
    gltf = manifest(FIXTURES / 'ruler-metres.gltf')
    gltf['nodes'][0]['children'] = [1, 2]
    gltf['nodes'][0]['translation'][0] = 4
    gltf['nodes'][2]['translation'] = [2, 0, 0]
    gltf['nodes'][2].pop('scale')
    primary.write_text(json.dumps(gltf) + '\n', encoding='utf-8')
    ifc = (FIXTURES / 'ruler-millimetres.ifc').read_text(encoding='utf-8')
    ifc = replace_once(ifc, '#40=IFCCARTESIANPOINT((2000.,0.,500.));',
                       '#40=IFCCARTESIANPOINT((2000.,0.,0.));')
    ifc = replace_once(ifc, '#41=IFCCARTESIANTRANSFORMATIONOPERATOR3DNONUNIFORM($,$,#40,2.,$,1.,0.5);',
                       '#41=IFCCARTESIANTRANSFORMATIONOPERATOR3D($,$,#40,1.,$);')
    bim.write_text(ifc, encoding='utf-8')
    return primary, bim


def verify_view(report, primary, bim):
    rows = sources(report)
    assert set(rows) == {'primary', 'bim'} and all(row['status'] == 'ready' for row in rows.values()), report
    assert Path(rows['primary']['path']).resolve() == primary and Path(rows['bim']['path']).resolve() == bim, rows
    assert not report['unresolved'] and report['selectedBimGuid'] == GUID, report
    assert report['section'] == SECTION and report['cameraPosition'] == CAMERA, report


def verify_picks(project):
    records = measurements(project)
    for name, source, unit, xs in (('IFC ruler', 'bim', 'mm', (1, 3)), ('glTF ruler', 'primary', 'cm', (5, 7))):
        record = records[name]
        assert record['canonicalUnit'] == 'm' and record['displayUnit'] == unit, record
        assert record['status'] == 'verified' and record['calibrationStatus'] == 'known', record
        assert math.isclose(record['canonicalValue'], 2.0, abs_tol=2e-5), record
        assert len(record['anchors']) == 2, record
        for anchor, x in zip(record['anchors'], xs):
            assert anchor['fromGeometry'] and anchor['status'] == 'verified' and anchor['source'], anchor
            assert anchor['source']['object']['sourceKey'] == source, anchor
            assert all(math.isclose(a, b, abs_tol=2e-5) for a, b in zip(anchor['worldPosition'], [x, 1, -2])), anchor
    return records


def verify_serialized_view(project):
    native = project['viewpointStateXml']
    tree = ElementTree.fromstring(native)
    camera = tree.find('.//Camera')
    assert camera is not None and [float(camera.get('Position' + axis)) for axis in 'XYZ'] == CAMERA, camera
    section = tree.find('.//SectionPlane')
    assert section is not None and section.get('Enabled') == 'true' and float(section.get('Offset')) == -0.5, section
    assert [float(section.get('Normal' + axis)) for axis in 'XYZ'] == [0.0, 1.0, 0.0], section
    assert project['selection']['sourceKey'] == 'bim' and project['selection']['ifcGuid'] == GUID, project['selection']
    return ElementTree.canonicalize(native, strip_text=True)


def verify_validation(log):
    messages = log.read_bytes().decode('utf-8', errors='replace')
    assert 'Inserted device layer "VK_LAYER_KHRONOS_validation"' in messages, log
    assert not re.search(r'VUID-|SYNC-HAZARD|Validation Error|\bhazard detected\b', messages, re.I), log


def release_capture(exe, work, environment, options, project, resaved):
    image = work / 'reopened-review.png'
    log = work / 'reopened-review.log'
    with log.open('wb') as stream:
        result = subprocess.run([str(exe), *options, '--review-project', str(project),
                                 '--save-review-project', str(resaved), '--warmup-frames', '3',
                                 '--capture-frame', '4', '--screenshot', str(image)], cwd=work,
                                env=environment, stdout=stream, stderr=subprocess.STDOUT, timeout=180)
    assert result.returncode == 0 and image.is_file(), log
    verify_validation(log)
    return manifest(image.with_suffix('.telemetry.json'))


def exercise(probe, production, work):
    (work / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    environment = {**os.environ, 'VK_LAYER_SETTINGS_PATH': str(work), 'VK_LOADER_DEBUG': 'layer',
                   'VK_LOADER_LAYERS_DISABLE': '~implicit~'}
    environment.pop('CONTAINER_TRUSTED_METADATA', None)
    options = ['--hidden', '--validation', '--width', '900', '--height', '640', '--msaa', '1',
               '--no-taa', '--no-bloom', '--no-ddgi', '--no-ray-query', '--no-native-ray-cache',
               '--render-technique', 'deferred-raster', '--sky', 'plain',
               '--asset-cache-dir', str(work / 'cache')]
    store = work / 'recovery-store'
    journal = ['--review-recovery-dir', str(store)]
    editors = []

    def start(name, arguments, interrupt=False):
        editor = ReviewEditor(probe, work / name, environment, [*options, *arguments], interrupt)
        editors.append(editor)
        return editor

    bundle = work / 'original'
    primary, bim = make_fixtures(bundle)
    source_hashes = {'gltf': digest(primary), 'ifc': digest(bim)}
    initial = bundle / 'review.vsrproject'
    try:
        author = start('author', ['--review-recovery-dir', str(work / 'author-recovery'),
                                   '--model', str(primary), '--bim-model', str(bim),
                                   '--camera-position', *map(str, CAMERA), '--camera-target', '4', '1', '-2'])
        author.state('both sources loaded', lambda state: not state['loading'] and state['primary'] and state['bim'])
        author.command('pick-measurement', name='IFC ruler', positions=[[1, 1, -2], [3, 1, -2]], millimeters=True)
        author.command('pick-measurement', name='glTF ruler', positions=[[5, 1, -2], [7, 1, -2]], millimeters=False)
        author.command('section', guid=GUID)
        saved = author.command('save', path=str(initial))
        verify_view(saved['reviewProject'], primary, bim)
        baseline = manifest(initial)
        expected_view = verify_serialized_view(baseline)
        expected = verify_picks(baseline)
        original_hash = digest(initial)
        author.close()
        print('Saved two geometry-bound rulers and a selected IFC section.', flush=True)

        moved = work / 'moved'
        bundle.rename(moved)
        primary, bim, initial = (moved / path.name for path in (primary, bim, initial))
        editor = start('moved-open', [*journal, '--review-project', str(initial)])
        state = editor.state('moved project', lambda state: 'reviewProject' in state and not state['loading'])
        verify_view(state['reviewProject'], primary, bim)
        assert all(row['status'] == 'Verified' for row in state['reviewProject']['measurements']), state
        editor.close()

        replacement = moved / 'relocated' / bim.name
        replacement.parent.mkdir()
        bim.rename(replacement)
        interrupted = start('relink-writer', [*journal, '--review-project', str(initial)], interrupt=True)
        state = interrupted.state('missing IFC', lambda state: 'reviewProject' in state and not state['loading'])
        rows = sources(state['reviewProject'])
        assert rows['primary']['status'] == 'ready' and rows['bim']['status'] == 'missing', rows
        by_name = measurements(state['reviewProject'])
        assert by_name['glTF ruler']['status'] == 'Verified' and by_name['IFC ruler']['status'] != 'Verified', by_name
        inspected = interrupted.command('inspect-relink', sourceKey='bim', path=str(replacement))
        assert inspected.get('identicalRelink') and not inspected['bim'], inspected
        relinked = interrupted.command('confirm-relink', sourceKey='bim', path=str(replacement))
        verify_view(relinked['reviewProject'], primary, replacement)
        linked_file = moved / 'relinked.vsrproject'
        interrupted.command('save', path=str(linked_file))
        linked = manifest(linked_file)
        assert measurements(linked) == expected, linked['measurements']
        assert sources(linked)['bim']['path'] == 'relocated/structure.ifc', linked['sources']
        assert verify_serialized_view(linked) == expected_view, linked_file
        linked_hash = digest(linked_file)
        print('Moved the review and relinked the missing, byte-identical IFC; both anchors verified again.', flush=True)

        completed_name = 'IFC ruler recovered after interruption'
        interrupted.command('rename', name=completed_name)
        checkpoint = interrupted.command('checkpoint')
        assert checkpoint['reviewRecovery']['dirty'] and checkpoint['reviewRecovery']['lastCheckpointSequence'] == 1, checkpoint
        descriptor, = store.rglob('checkpoint-1.json')
        assert digest(descriptor.with_suffix('.vsrproject')) == manifest(descriptor)['payloadFingerprint']['sha256']
        interrupted.command('rename', name='Abandoned ruler edit')
        interrupted.issue('checkpoint')

        def boundary():
            try:
                lines = (interrupted.work / 'interrupted-checkpoint.txt').read_text(encoding='utf-8').splitlines()
                return lines if len(lines) == 3 else None
            except OSError:
                return None

        pid, published, temporary = interrupted.wait('flushed descriptor before atomic publication', boundary)
        published, temporary = Path(published), Path(temporary)
        assert int(pid) == interrupted.process.pid and not published.exists() and published.parent == descriptor.parent
        abandoned = published.with_suffix('.vsrproject')
        staged = manifest(temporary)
        assert staged['sequence'] == 2 and digest(abandoned) == staged['payloadFingerprint']['sha256']
        assert 'Abandoned ruler edit' in measurements(manifest(abandoned))
        assert interrupted.process.poll() is None
        interrupted.process.kill()
        assert interrupted.process.wait(30) != 0
        assert temporary.exists() and not published.exists(), temporary
        verify_validation(interrupted.log)

        # Complete a second copy with valid metadata just above the normal
        # budget. Keep the interrupted original for the fallback test below.
        large_store = work / 'large-recovery'
        large_stream = shutil.copytree(descriptor.parent, large_store / descriptor.parent.name)
        payload = large_stream / abandoned.name
        payload.write_bytes(payload.read_bytes().ljust(32 * 1024 * 1024 + 1, b' '))
        staged['payloadFingerprint'] = {'sha256': digest(payload), 'byteSize': payload.stat().st_size}
        (large_stream / published.name).write_text(json.dumps(staged), encoding='utf-8')
        large_options = ['--review-recovery-dir', str(large_store), '--review-project', str(linked_file)]
        normal = start('default-recovery', large_options)
        offered = normal.state('blocked checkpoint', lambda s: s.get('reviewRecovery', {}).get('offerOnStartup'))
        choice, = offered['reviewRecovery']['candidates']
        assert choice['sequence'] == 2 and not choice['fellBack'], choice
        assert '--trusted-metadata' in choice['unavailableReason'], choice
        normal.close()
        assert digest(payload) == staged['payloadFingerprint']['sha256']
        assert (large_stream / descriptor.name).is_file()
        trusted = start('trusted-recovery', [*large_options, '--trusted-metadata'])
        offered = trusted.state('trusted checkpoint', lambda s: s.get('reviewRecovery', {}).get('offerOnStartup'))
        choice, = offered['reviewRecovery']['candidates']
        assert choice['sequence'] == 2 and 'unavailableReason' not in choice, choice
        trusted.command('recover', candidate=choice['id'])
        latest = trusted.state('large checkpoint recovery', lambda s: s['reviewRecovery']['recovered'])
        assert 'Abandoned ruler edit' in measurements(latest['reviewProject']), latest
        trusted.close()
        print('Default launch preserved both checkpoints. Trusted launch recovered the larger second edit.', flush=True)

        recovery = start('recovered-open', [*journal, '--review-project', str(linked_file)])
        offered = recovery.state('offered checkpoint', lambda state: state.get('reviewRecovery', {}).get('offerOnStartup'))
        choice, = offered['reviewRecovery']['candidates']
        assert choice['sequence'] == 1 and choice['fellBack'] and Path(choice['base']).resolve() == linked_file, choice
        assert set(measurements(offered['reviewProject'])) == set(expected), offered
        recovery.command('inspect-recovery', candidate=choice['id'])
        signed = recovery.state('recovery inspection', lambda state: state['reviewRecovery'].get('inspection'))
        assert not signed['reviewRecovery']['inspection']['sourceIssues'], signed
        assert set(measurements(signed['reviewProject'])) == set(expected), signed
        recovery.command('recover', candidate=choice['id'])
        recovered = recovery.state('explicit recovery', lambda state: state['reviewRecovery']['recovered'])
        verify_view(recovered['reviewProject'], primary, replacement)
        expected[completed_name] = expected.pop('IFC ruler') | {'name': completed_name}
        assert set(measurements(recovered['reviewProject'])) == set(expected), recovered
        assert recovered['reviewRecovery']['dirty'], recovered
        persisted = moved / 'recovered.vsrproject'
        saved = recovery.command('save', path=str(persisted))
        assert not saved['reviewRecovery']['dirty'], saved
        recovered_manifest = manifest(persisted)
        assert verify_serialized_view(recovered_manifest) == expected_view, persisted
        assert measurements(recovered_manifest) == expected, recovered_manifest['measurements']
        recovery.close()

        reopened_copy = moved / 'reopened.vsrproject'
        telemetry = release_capture(production, work, environment, [*options, *journal], persisted, reopened_copy)
        report = telemetry['reviewProject']
        verify_view(report, primary, replacement)
        assert not telemetry['reviewRecovery']['dirty'] and not telemetry['reviewRecovery']['offerOnStartup'], telemetry
        reopened_manifest = manifest(reopened_copy)
        assert verify_serialized_view(reopened_manifest) == expected_view, reopened_copy
        assert measurements(reopened_manifest) == expected, reopened_manifest['measurements']
        assert digest(primary) == source_hashes['gltf'] and digest(replacement) == source_hashes['ifc']
        assert digest(initial) == original_hash and digest(linked_file) == linked_hash
        (work / 'proof-summary.json').write_text(json.dumps({
            'build': telemetry['build'], 'selectedIfcGuid': GUID, 'section': SECTION, 'camera': CAMERA,
            'interruptionProcess': int(pid), 'lastCompleteCheckpoint': choice['sequence'],
            'interruptedCheckpoint': 2, 'sourceSha256': source_hashes,
            'manualProjectSha256': linked_hash, 'measurements': expected,
            'recoveredProject': str(persisted.relative_to(work)),
            'reopenedProject': str(reopened_copy.relative_to(work)),
        }, indent=2) + '\n', encoding='utf-8')
        print('Recovered checkpoint 1 after interrupting checkpoint 2. Release reopen preserved both exact rulers, units, selected GUID, section and source SHA-256.', flush=True)
    finally:
        for editor in reversed(editors):
            if editor.process.poll() is None:
                editor.process.kill()
                editor.process.wait(30)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', required=True, type=Path)
    parser.add_argument('--output-dir', required=True, type=Path)
    parser.add_argument('--probe-exe', type=Path, help='Reuse a matching private test executable')
    args = parser.parse_args()
    if os.name != 'nt':
        raise RuntimeError('This release check requires Windows')
    build = args.build_dir.resolve(strict=True)
    work = args.output_dir.resolve() / datetime.now(timezone.utc).strftime('project-review-%Y%m%d-%H%M%S-%f')
    work.mkdir(parents=True)
    print(f'Evidence {work}', flush=True)
    production = (build / 'VulkanSceneRenderer.exe').resolve(strict=True)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(build, work)
    exercise(probe, production, work)


if __name__ == '__main__':
    main()
