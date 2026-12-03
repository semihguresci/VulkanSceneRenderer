"""Exercise calibrated photograph registration with actual IFC viewport picks."""

import argparse
import json
import math
from pathlib import Path
from tempfile import mkdtemp

import numpy as np
from PIL import Image, ImageColor, ImageDraw

import bim_ifc_federation_windows_runtime_regression as federation


SIZE = (800, 600)
PHOTO_SIZE = (744, 496)
LENS = {'width': PHOTO_SIZE[0], 'height': PHOTO_SIZE[1], 'fx': 610., 'fy': 592.,
        'cx': 367., 'cy': 252., 'nearMetres': .05, 'farMetres': 45.,
        'distortion': [-.048, .012, -.001, .002, 0.]}
POSITIONS = [(-1.75, -.85, -.8), (.02, -.85, .45), (1.7, -.85, -.2),
             (-1.75, .08, .35), (.02, .08, -.5), (1.7, .08, .68),
             (-1.75, 1.05, -.13), (.02, 1.05, .6), (1.7, 1.05, -.65)]
COLORS = ['#fa794f', '#559bce', '#a6be52', '#d2a35a', '#b483d2', '#72c7c2',
          '#d7bc63', '#ef87a0', '#80ab7a']
BLOCK_SIZE = np.array([.56, .48, .26])
SOURCE_NAME = 'Photograph registration landmarks'


HOOK = r'''
  using ProbeJson = nlohmann::json;
  static unsigned sequence = 1;
  std::ifstream input("photo-request-" + std::to_string(sequence) + ".json");
  const bool probe = input.is_open();
  std::string action, probeError;
  if (probe) {
    try {
      const auto data = ProbeJson::parse(input);
      action = data.at("action").get<std::string>();
      if (!photoRegistration_) photoRegistration_ = std::make_shared<PhotoRegistrationState>();
      subs_.guiManager->openPhotoRegistration();
      if (action == "pick") {
        clearSelectedMeshNode();
        selectMeshNodeAtCursor(data.at("x").get<double>(), data.at("y").get<double>());
      } else if (action == "capture-review") {
        requestScreenshot(util::pathFromUtf8(data.at("path").get<std::string>()), false);
      } else if (action == "msaa") {
        const auto samples = data.at("samples").get<uint32_t>();
        if (std::ranges::find(supportedMsaaSamples_, samples) == supportedMsaaSamples_.end())
          throw std::invalid_argument("Unsupported MSAA sample count for the photo replay.");
        pendingMsaaSampleCount_ = static_cast<VkSampleCountFlagBits>(samples);
      } else if (action != "snapshot") {
        const auto kind = [&] {
          if (action == "photo") return Action::LoadPhoto;
          if (action == "open") return Action::LoadRegistration;
          if (action == "save") return Action::SaveRegistration;
          if (action == "calibration") return Action::SetCalibration;
          if (action == "pair") return Action::AddPair;
          if (action == "solve") return Action::Solve;
          if (action == "preview") return Action::SetPreview;
          throw std::invalid_argument("Unknown photograph probe action.");
        }();
        ui::PhotoRegistrationUiAction request{.kind = kind, .path = data.value("path", std::string{}),
                                               .enabled = data.value("enabled", false)};
        if (kind == Action::AddPair) {
          const auto pixel = data.at("pixel").get<std::array<double, 2>>();
          request.pixel = {pixel[0], pixel[1]};
        }
        if (kind == Action::SetCalibration) {
          const auto& lens = data.at("lens");
          request.calibration = {.width = lens.at("width").get<uint32_t>(),
              .height = lens.at("height").get<uint32_t>(), .fx = lens.at("fx").get<double>(),
              .fy = lens.at("fy").get<double>(), .cx = lens.at("cx").get<double>(), .cy = lens.at("cy").get<double>(),
              .nearMeters = lens.at("nearMetres").get<double>(), .farMeters = lens.at("farMetres").get<double>()};
          const auto distortion = lens.at("distortion").get<std::array<double, 5>>();
          request.calibration.distortion = robotics::SensorCameraDistortion{
              distortion[0], distortion[1], distortion[2], distortion[3], distortion[4]};
        }
        photoRegistration_->queued = std::move(request);
      }
    } catch (const std::exception& error) { probeError = error.what(); }
  }
  // Reply after the real request handler, including its early-return paths.
  const auto observeProbe = std::shared_ptr<void>(nullptr, [&](void*) {
    if (!probe) return;
    ProbeJson reply{{"action", action}, {"probeError", probeError}};
    if (photoRegistration_) {
      const auto& photo = *photoRegistration_;
      reply.update(ProbeJson{{"status", photo.message}, {"failed", photo.error}, {"loading", photo.loading.valid()},
          {"imageGeneration", photo.imageGeneration}, {"hasCalibration", bool(photo.calibration)},
          {"pairCount", photo.points.size()}, {"preview", bool(photoRegistrationCamera_)},
          {"hasPhotoTexture", photo.raw.descriptor != VK_NULL_HANDLE},
          {"hasRectification", photo.rectified.descriptor != VK_NULL_HANDLE},
          {"samples", static_cast<uint32_t>(msaaSampleCount_)}, {"supportedSamples", supportedMsaaSamples_}});
      if (photo.photo) {
        const auto& image = photo.photo->image.mips.front();
        reply["size"] = {image.width, image.height};
      }
      if (photo.fit) {
        const auto* pose = glm::value_ptr(photo.fit->projectFromCamera);
        reply["pose"] = std::vector(pose, pose + 16);
        reply["inlierCount"] = photo.fit->inlierCount;
        reply["inlierRmsPixels"] = photo.fit->inlierRmsPixels;
        reply["checkRmsPixels"] = photo.fit->checkRmsPixels ? ProbeJson(*photo.fit->checkRmsPixels) : ProbeJson(nullptr);
      }
    }
    if (const auto* bim = subs_.bimManager.get(); bim && bim->hasScene()) {
      const double scale = bim->modelMetersPerRendererUnit().value_or(0.0);
      reply["metresPerRendererUnit"] = scale;
      if (selectionNavigationAnchor_.valid && selectionNavigationAnchor_.bimObject == selectedBimObjectIndex_) {
        if (const auto metadata = bim->metadataForObject(selectedBimObjectIndex_)) {
          const auto point = glm::dvec3(selectionNavigationAnchor_.point) * scale;
          reply["pick"] = {{"guid", metadata->guid}, {"projectMetres", {point.x, point.y, point.z}}};
        }
      }
    }
    const auto* camera = glm::value_ptr(buffers_.cameraData.unjitteredViewProj);
    reply["viewProjection"] = std::vector(camera, camera + 16);
    const auto extent = svc_.swapChainManager.extent();
    reply["extent"] = {extent.width, extent.height};
    if (photoRegistrationCamera_) {
      const auto* preview = glm::value_ptr(photoRegistrationCamera_->data.unjitteredViewProj);
      reply["previewProjection"] = std::vector(preview, preview + 16);
    }
    std::ofstream output("photo-response-" + std::to_string(sequence++) + ".json", std::ios::binary);
    output << reply.dump() << '\n';
  });
'''


def build_probe(build, work):
    ninja = federation.release_ninja(build)
    source = federation.REPO / 'src/renderer/core/RendererFrontendPhotoRegistration.cpp'
    code = source.read_text(encoding='utf-8')
    entry = 'void RendererFrontend::processPhotoRegistration() {\n'
    code = '#include <nlohmann/json.hpp>\n#include <glm/gtc/type_ptr.hpp>\n' + federation.replace_once(code, entry, entry + HOOK)
    target = f'src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/{source.name}.obj'
    objects = [federation.compile_copy(ninja, build, work, source, code, target)]

    source = federation.REPO / 'src/renderer/core/RendererFrontendIfcFederation.cpp'
    code = source.read_text(encoding='utf-8')
    code = federation.replace_once(code, '  const auto request = gui.consumeIfcSourcesRequest();\n', federation.REQUEST)
    code = federation.replace_once(code, '  if (!request && !ifcFederation_) return;\n',
                                   '  if (!probe && !request && !ifcFederation_) return;\n')
    assignment = '  gui.setIfcSourcesUiState(std::move(state));\n'
    code = federation.replace_once(code, assignment, federation.OBSERVATION + assignment)
    code = ('#include "Container/renderer/core/RendererBuildMetadata.h"\n'
            '#include "Container/renderer/core/IfcTerrainLayer.h"\n'
            '#include "Container/renderer/scene/CameraController.h"\n'
            '#include <fstream>\n#include <ranges>\n#include <unordered_map>\n#include <GLFW/glfw3.h>\n' + code)
    target = f'src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/{source.name}.obj'
    objects.append(federation.compile_copy(ninja, build, work, source, code, target))
    return federation.link_probe(ninja, build, work, objects)


class PhotoProbe:
    def __init__(self, editor):
        self.editor = editor
        self.sequence = 0

    def command(self, action, **data):
        self.sequence += 1
        root = self.editor.work
        request = root / f'photo-request-{self.sequence}.json'
        temporary = request.with_suffix('.tmp')
        temporary.write_text(json.dumps({'action': action, **data}), encoding='utf-8')
        temporary.replace(request)
        response = root / f'photo-response-{self.sequence}.json'

        def read():
            try:
                content = response.read_bytes()
                return json.loads(content) if content.endswith(b'\n') else None
            except (OSError, ValueError):
                return None

        state = self.editor.wait(action, read)
        assert state['action'] == action and not state['probeError'], state
        return state

    def state(self, label, predicate):
        def check():
            state = self.command('snapshot')
            return state if predicate(state) or state['failed'] else None

        state = self.editor.wait(label, check)
        assert not state['failed'], state
        return state


def ifc_model(path):
    template = federation.FIXTURES / 'federation-architecture-millimetres.ifc'
    header = template.read_text(encoding='utf-8').split('#20=')[0].replace('.MILLI.,.METRE.', '$,.METRE.')
    elements = []
    for index, (x, y, z) in enumerate(POSITIONS):
        n = 100 + 10 * index
        w, h, d = BLOCK_SIZE
        guid = f'100000000000000000{index:04d}'
        header += f"""#{n}=IFCCARTESIANPOINT(({x:.5f},{-z:.5f},{y-h/2:.5f}));
#{n+1}=IFCAXIS2PLACEMENT3D(#{n},#5,#6);
#{n+2}=IFCLOCALPLACEMENT(#13,#{n+1});
#{n+3}=IFCRECTANGLEPROFILEDEF(.AREA.,$,$,{w:.5f},{d:.5f});
#{n+4}=IFCEXTRUDEDAREASOLID(#{n+3},#7,#5,{h:.5f});
#{n+5}=IFCSHAPEREPRESENTATION(#9,'Body','SweptSolid',(#{n+4}));
#{n+6}=IFCPRODUCTDEFINITIONSHAPE($,$,(#{n+5}));
#{n+7}=IFCBUILDINGELEMENTPROXY('{guid}',$,'Landmark {index+1}',$,$,#{n+2},#{n+6},$,.NOTDEFINED.);
"""
        elements.append(f'#{n+7}')
    header += f"#200=IFCRELCONTAINEDINSPATIALSTRUCTURE('1000000000000000000100',$,$,$,({','.join(elements)}),#14);\n"
    path.write_text(header + 'ENDSEC;\nEND-ISO-10303-21;\n', encoding='ascii')


def camera_pose():
    eye = np.array([.73, .41, 6.8])
    forward = np.array([-.11, .13, 0.]) - eye
    forward /= np.linalg.norm(forward)
    right = np.cross(forward, [0., 1., 0.])
    right /= np.linalg.norm(right)
    up = np.cross(right, forward)
    roll = math.radians(8.)
    pose = np.eye(4)
    pose[:3, :3] = np.column_stack((right * math.cos(roll) + up * math.sin(roll),
                                   up * math.cos(roll) - right * math.sin(roll), -forward))
    pose[:3, 3] = eye
    return pose


def project(points, pose, distorted=True):
    local = (np.asarray(points) - pose[:3, 3]) @ pose[:3, :3]
    x, y = (-local[..., 0] / local[..., 2], local[..., 1] / local[..., 2])
    if distorted:
        k1, k2, p1, p2, k3 = LENS['distortion']
        r2 = x * x + y * y
        radial = 1 + r2 * (k1 + r2 * (k2 + r2 * k3))
        x, y = (x * radial + 2 * p1 * x * y + p2 * (r2 + 2 * x * x),
                y * radial + p1 * (r2 + 2 * y * y) + 2 * p2 * x * y)
    return np.stack((LENS['fx'] * x + LENS['cx'], LENS['fy'] * y + LENS['cy']), axis=-1)


def reference_photo(path, pose):
    image = Image.new('RGB', PHOTO_SIZE, '#242d3b')
    draw = ImageDraw.Draw(image)
    for index, centre in enumerate(POSITIONS):
        front = np.array(centre) + np.array([0., 0., BLOCK_SIZE[2] / 2])
        offsets = np.array([[-1, -1, 0], [1, -1, 0], [1, 1, 0], [-1, 1, 0]]) * BLOCK_SIZE / 2
        draw.polygon([tuple(pixel) for pixel in project(front + offsets, pose)], fill=COLORS[index])
        x, y = project(front, pose)
        draw.ellipse((x - 3, y - 3, x + 3, y + 3), fill='white')
    image.save(path)


def viewport_pixel(point, state, matrix='viewProjection', extent=SIZE):
    transform = np.asarray(state[matrix]).reshape(4, 4).T
    homogeneous = np.append(np.asarray(point) / state['metresPerRendererUnit'], 1.)
    clip = transform @ homogeneous
    return (clip[:2] / clip[3] * [.5, -.5] + .5) * extent


def setup(work):
    work.mkdir(parents=True, exist_ok=True)
    model = work / 'landmarks.ifc'
    photo = work / 'known-camera.png'
    saved = work / 'aligned.vsrphotoregistration'
    ifc_model(model)
    truth = camera_pose()
    reference_photo(photo, truth)
    return model, photo, saved, truth


def info(probe, *, error=None):
    state = probe.command('snapshot')
    if error is None:
        assert not state['failed'], state
    else:
        assert state['failed'] and error in state['status'], state
    return state


def review_capture(editor, probe, path, state):
    probe.command('capture-review', path=str(path))
    federation.wait_for_png(editor, path)
    sidecar = path.with_suffix('.png.capture.json')
    metadata = editor.wait('review capture metadata', lambda: json.loads(sidecar.read_bytes())
                           if sidecar.exists() else None)
    assert metadata['includesUi'], metadata
    with Image.open(path) as image:
        assert image.size == tuple(state['extent']), (path, image.size, state['extent'])
        pixels = np.asarray(image.convert('RGB'), dtype=np.float64)
    # Each left-column block is completely inside the photograph half of the
    # wipe. Sample away from its white centre marker and boundary.
    errors = []
    for index in (0, 3, 6):
        point = np.asarray(POSITIONS[index]) + [0., 0., BLOCK_SIZE[2] / 2]
        xy = viewport_pixel(point, state, 'previewProjection', state['extent'])
        x, y = np.round(xy + [-11, -4]).astype(int)
        color = pixels[y - 1:y + 2, x - 1:x + 2].mean(axis=(0, 1))
        errors.append(float(np.max(np.abs(color - ImageColor.getrgb(COLORS[index])))))
    assert max(errors) < 14, (path, errors)
    return {'path': path.name, 'sampleCount': state['samples'], 'extent': state['extent'], 'photoRgbErrors': errors}


def replay(probe_path, work, revision):
    package = work / 'original'
    model, photo, saved, truth = setup(package)
    settings = federation.editor_settings(work)
    flags = settings[1]
    flags[flags.index('--width') + 1] = str(SIZE[0])
    flags[flags.index('--height') + 1] = str(SIZE[1])
    flags.extend(['--model', '', '--camera-fov', '48'])
    workspace = package / 'landmarks.vsrfederation'
    original = federation.fingerprint(model)
    camera = None
    picked = []
    with federation.running_editor(probe_path, work / 'editor-first', settings, revision) as editor:
        federation.wait_operation(editor, 'add', name=SOURCE_NAME, path=str(model))
        federation.wait_operation(editor, 'save', path=str(workspace))
        workspace_fingerprint = federation.fingerprint(workspace)
        editor.command('aim', eye=[0., .1, 5.], yaw=90., pitch=0.)
        probe = PhotoProbe(editor)
        probe.command('photo', path=str(photo))
        assert probe.state('decoded image', lambda row: row['imageGeneration'] == 1)['size'] == list(PHOTO_SIZE)
        probe.command('calibration', lens={**LENS, 'width': LENS['width'] + 1})
        info(probe, error='dimensions must match')
        probe.command('calibration', lens=LENS)
        state = info(probe)
        assert state['hasCalibration']
        for index, centre in enumerate(POSITIONS):
            point = np.asarray(centre) + [0., 0., BLOCK_SIZE[2] / 2]
            screen = viewport_pixel(point, state)
            selection = probe.command('pick', x=float(screen[0]), y=float(screen[1]))
            hit = selection.get('pick')
            assert hit and hit['guid'] == f'100000000000000000{index:04d}', (index, screen, selection)
            np.testing.assert_allclose(hit['projectMetres'], point, atol=.012, rtol=0)
            # Use the known synthetic photo points. One correspondence is wrong;
            # two points are reserved for a validation independent of fitting.
            pixel = project(point, truth)
            if index == 6:
                pixel += [65., -38.]
            picked.append(hit)
            result = probe.command('pair', pixel=pixel.tolist(), enabled=index >= 7)
            assert not result['failed'] and result['pairCount'] == index + 1, result
        probe.command('solve')
        solved = info(probe)
        assert solved['inlierCount'] == 6, solved
        pose = np.asarray(solved['pose']).reshape(4, 4).T
        translation_error = float(np.linalg.norm(pose[:3, 3] - truth[:3, 3]))
        radians = math.acos(np.clip((np.trace(pose[:3, :3].T @ truth[:3, :3]) - 1.) / 2., -1., 1.))
        rotation_error = math.degrees(radians)
        assert translation_error < .025 and rotation_error < .25, (translation_error, rotation_error)
        assert solved['checkRmsPixels'] < 1.3, solved
        editor_projection = np.asarray(solved['viewProjection'])
        probe.command('preview', enabled=True)
        camera = info(probe)
        assert camera['preview'] and camera['hasRectification'], camera
        width, height = SIZE
        fraction = min(width / PHOTO_SIZE[0], height / PHOTO_SIZE[1])
        inset = (np.array(SIZE) - np.array(PHOTO_SIZE) * fraction) / 2.
        for hit in picked[7:]:
            world = hit['projectMetres']
            expected = project(world, truth, distorted=False) * fraction + inset
            np.testing.assert_allclose(viewport_pixel(world, camera, 'previewProjection'), expected, atol=1.5, rtol=0)
        screenshot = work / 'aligned-model.png'
        editor.command('screenshot', path=str(screenshot))
        federation.wait_for_png(editor, screenshot)
        review = review_capture(editor, probe, work / 'aligned-review.png', camera)

        supported = camera['supportedSamples']
        requested = next((samples for samples in (4, 2, 8, 16, 32, 64) if samples in supported), None)
        if requested:
            assert camera['samples'] == 1, camera
            probe.command('msaa', samples=requested)
            live = probe.state('restored photo overlay after MSAA recreation',
                               lambda row: row['samples'] == requested and row['hasPhotoTexture'] and row['hasRectification'])
        else:
            resized = [640, 480]
            editor.command('resize-window', size=resized)
            live = probe.state('restored photo overlay after window resize',
                               lambda row: row['extent'] == resized and row['hasPhotoTexture'] and row['hasRectification'])
        assert live['preview'] and live['pose'] == solved['pose'] and live['pairCount'] == 9, live
        assert live['imageGeneration'] == camera['imageGeneration'] and live['hasCalibration'], live
        np.testing.assert_allclose(live['previewProjection'], camera['previewProjection'], atol=1e-6, rtol=0)
        recreated_review = review_capture(editor, probe, work / 'recreated-review.png', live)
        probe.command('save', path=str(saved))
        assert saved.is_file(), info(probe)
        probe.command('preview', enabled=False)
        restored = info(probe)
        assert not restored['preview']
        np.testing.assert_allclose(restored['viewProjection'], editor_projection, atol=1e-6, rtol=0)

    document = json.loads(saved.read_bytes())
    assert document['photo']['path'] == photo.name and document['model']['path'] == workspace.name, document
    assert not document['landmarks'][6]['residual']['inlier']
    assert all(point['checkOnly'] for point in document['landmarks'][7:])
    relocated = package.rename(work / 'relocated')
    model, workspace, photo, saved = (relocated / path.name for path in (model, workspace, photo, saved))
    with federation.running_editor(probe_path, work / 'editor-reopen', settings, revision) as editor:
        federation.wait_operation(editor, 'open', path=str(workspace))
        probe = PhotoProbe(editor)
        probe.command('open', path=str(saved))
        reopened = probe.state('saved registration', lambda row: row['imageGeneration'] == 1)
        assert reopened['pose'] == solved['pose'] and reopened['pairCount'] == 9, reopened
        assert not reopened['preview']
        probe.command('preview', enabled=True)
        np.testing.assert_allclose(info(probe)['previewProjection'], camera['previewProjection'], atol=1e-6, rtol=0)
    assert federation.fingerprint(model) == original
    assert federation.fingerprint(workspace) == workspace_fingerprint
    for log in work.glob('editor-*/editor.log'):
        text = log.read_text(encoding='utf-8', errors='replace')
        assert 'Validation Error' not in text and 'VUID-' not in text, log
    receipt = {'cameraFit': {'translationErrorMetres': translation_error, 'rotationErrorDegrees': rotation_error,
                            'heldOutRmsPixels': solved['checkRmsPixels'], 'inlierRmsPixels': solved['inlierRmsPixels']},
               'modelFingerprint': original, 'referenceImage': photo.relative_to(work).as_posix(),
               'workspaceFingerprint': workspace_fingerprint, 'alignedModel': screenshot.name, 'review': review,
               'recreatedReview': recreated_review,
               'registration': saved.relative_to(work).as_posix(), 'editorCameraRestored': True,
               'originalCalibration': LENS,
               'knownProjectFromCamera': truth.ravel(order='F').tolist(), 'landmarks': picked}
    (work / 'photo-registration-evidence.json').write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
    print(f'Verified native calibration, IFC picks, pose solve, preview and reopen in {work}', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--probe-exe', type=Path)
    parser.add_argument('--expected-revision')
    args = parser.parse_args()
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='bim-photo-registration-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(args.build_dir.resolve(strict=True), work)
    replay(probe, work, args.expected_revision)


if __name__ == '__main__':
    main()
