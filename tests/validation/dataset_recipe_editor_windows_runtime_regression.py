"""Exercise the docked recipe editor, its undo history and the installed capture CLI."""

import argparse
import json
import math
import os
from contextlib import contextmanager
from pathlib import Path
from shutil import copyfile, copytree
import subprocess
from tempfile import mkdtemp

from bim_sensor_camera_runtime_regression import INTRINSICS, read_exr, write_json
from gltf_sensor_camera_runtime_regression import CHANNELS, FIRST, SECOND, fingerprint, write_fixture, y_up
from keyboard_review_windows_runtime_regression import (
    OBSERVATION_HEADER, PROBE_HEADER, VK, compile_copy, replace_once,
)
from review_project_windows_runtime_regression import REPO, ReviewEditor, link_probe, release_ninja


PANEL = 'Dataset Recipe'
SHARED_CLASS = 71
SEED = '16180339887498948482'
VIEWPORT_POSITION = (0.063, 0.07, 0.082)
VIEWPORT_FOV = 60

# Inject setup/diagnostic commands into the normal controller in a private
# executable. The client can observe the real state and invoke the same typed
# requests as the panel. Keyboard actions still enter through the hidden HWND.
REQUEST_PROBE = r'''
  static unsigned recipeProbeSequence = 1;
  std::ifstream recipeProbeInput("project-request-" + std::to_string(recipeProbeSequence) + ".json");
  const bool recipeProbe = recipeProbeInput.is_open();
  std::string recipeProbeAction, recipeProbeError;
  if (recipeProbe) {
    try {
      using Request = ui::DatasetRecipeRequest;
      using Command = Request::Command;
      const auto probe = nlohmann::json::parse(recipeProbeInput);
      recipeProbeAction = probe.at("action").get<std::string>();
      if (recipeProbeAction == "show") {
        gui.setDatasetRecipeVisible(true);
      } else if (recipeProbeAction == "create") {
        request = Request{.command = Command::Create};
      } else if (recipeProbeAction == "camera") {
        const auto& view = gui.datasetRecipeState();
        if (!view.draft) throw std::runtime_error("Expected a mounted recipe");
        auto edited = std::make_shared<dataset::RecipeDraft>(*view.draft);
        edited->recipe["camera"] = probe.at("camera");
        request = Request{.command = Command::Edit, .draft = std::move(edited)};
      } else if (recipeProbeAction == "pick") {
        const auto world = probe.at("world").get<std::array<float, 3>>();
        const auto clip = buffers_.cameraData.viewProj * glm::vec4(world[0], world[1], world[2], 1.0f);
        if (clip.w <= 0.0f) throw std::runtime_error("Fixture part lies behind the viewport camera");
        const auto extent = svc_.swapChainManager.extent();
        selectMeshNodeAtCursor((0.5 + 0.5 * clip.x / clip.w) * extent.width,
                               (0.5 - 0.5 * clip.y / clip.w) * extent.height);
      } else if (recipeProbeAction == "close") {
        glfwSetWindowShouldClose(svc_.nativeWindow, GLFW_TRUE);
      } else if (recipeProbeAction != "snapshot") {
        throw std::runtime_error("Unrecognized dataset recipe probe command");
      }
    } catch (const std::exception& exception) {
      recipeProbeError = exception.what();
    }
  }
  const auto recipeProbeReply = [&]() noexcept {
    if (!recipeProbe) return;
    try {
      using Json = nlohmann::json;
      const auto& view = gui.datasetRecipeState();
      Json reply{{"action", recipeProbeAction}, {"error", recipeProbeError},
          {"build", rendererBuildMetadata()}, {"status", view.status}, {"fieldError", view.fieldError},
          {"canCreate", view.canCreate}, {"busy", view.busy}, {"dirty", view.dirty},
          {"canUndo", view.canUndo}, {"canRedo", view.canRedo}, {"previewId", view.previewSampleId},
          {"previewTexture", view.previewTextureId}, {"previewExtent", {view.previewWidth, view.previewHeight}},
          {"node", view.selectedNode ? Json(*view.selectedNode) : Json(nullptr)}};
      if (view.draft) {
        reply["recipe"] = view.draft->recipe;
        reply["taxonomy"] = view.draft->taxonomy;
        reply["labels"] = view.draft->labels;
      }
      if (datasetRecipe_ && datasetRecipe_->preview)
        reply["previewExr"] = util::pathToUtf8(datasetRecipe_->preview->exr);
      std::ofstream output("project-response-" + std::to_string(recipeProbeSequence++) + ".json", std::ios::binary);
      output << reply.dump() << '\n';
    } catch (...) {
      // The test reports an absent receipt with the native log path.
    }
  };
  struct RecipeProbeReplyOnReturn {
    const decltype(recipeProbeReply)& send;
    ~RecipeProbeReplyOnReturn() { send(); }
  } recipeProbeReplyOnReturn{recipeProbeReply};
'''


def build_probe(build, work):
    ninja = release_ninja(build)
    # Keep the existing discussion of keyboard and mouse injection in one
    # playback implementation. Add only a window-focus setup and observations.
    visibility_header = work / 'dataset_recipe_visibility_probe.h'
    visibility_header.write_text('''#pragma once
namespace dataset_recipe_test {
inline bool centerPreview{};
inline int visiblePreviewFrame{-1};
}
''', encoding='utf-8')
    private_header = work / 'dataset_recipe_keyboard_probe.h'
    keyboard = replace_once(PROBE_HEADER.read_text(encoding='utf-8'),
                            '#include "windows_keyboard_review_observation.h"',
                            f'#include "{OBSERVATION_HEADER.as_posix()}"\n'
                            f'#include "{visibility_header.as_posix()}"')
    keyboard = replace_once(keyboard, '    } else if (action_ == "diagnostics-size") {',
                            f'    }} else if (action_ == "recipe-focus") {{\n'
                            f'      ImGui::SetWindowFocus("{PANEL}");\n'
                            '    } else if (action_ == "recipe-center-preview") {\n'
                            '      dataset_recipe_test::centerPreview = true;\n'
                            '    } else if (action_ == "diagnostics-size") {')
    keyboard = replace_once(keyboard, '      result["frame"] = context->FrameCount;',
                            f'''      if (auto* recipe = ImGui::FindWindowByName("{PANEL}")) {{
        result["recipeWindow"] = {{{{"dock", recipe->DockId}},
            {{"size", {{recipe->Size.x, recipe->Size.y}}}},
            {{"previewVisible", dataset_recipe_test::visiblePreviewFrame == context->FrameCount}},
            {{"visible", !recipe->Hidden && !recipe->Collapsed && recipe->LastFrameActive == context->FrameCount}}}};
      }}
      result["frame"] = context->FrameCount;''')
    private_header.write_text(keyboard, encoding='utf-8')

    application = REPO / 'src/app/Application.cpp'
    app = replace_once(application.read_text(encoding='utf-8'), '#include <dwmapi.h>',
                       f'#include <dwmapi.h>\n#include "{private_header.as_posix()}"')
    app = replace_once(app, '  uint64_t captureTick = 0;\n  while (!window_->shouldClose()) {',
                       '  uint64_t captureTick = 0;\n  keyboard_review_test::Playback playback;\n'
                       '  while (!window_->shouldClose()) {')
    app = replace_once(app, '    window_->pollEvents();\n    renderer_->processInput(dt);',
                       '    window_->pollEvents();\n'
                       '    playback.beforeFrame(window_->getNativeWindow(), *renderer_);\n'
                       '    renderer_->processInput(dt);')
    app = replace_once(app, '    renderer_->drawFrame(framebufferResized_);\n'
                       '    if (renderer_->gfxCaptureComplete()) break;',
                       '    renderer_->drawFrame(framebufferResized_);\n'
                       '    playback.afterFrame(window_->getNativeWindow(), *renderer_);\n'
                       '    if (renderer_->gfxCaptureComplete()) break;')

    frontend = REPO / 'src/renderer/core/RendererFrontendDatasetRecipe.cpp'
    code = ('#include "Container/renderer/core/RendererBuildMetadata.h"\n'
            '#include <array>\n#include <fstream>\n#include <GLFW/glfw3.h>\n' +
            frontend.read_text(encoding='utf-8'))
    code = replace_once(code, '  auto request = gui.consumeDatasetRecipeRequest();',
                        '  auto request = gui.consumeDatasetRecipeRequest();\n' + REQUEST_PROBE)

    panel = REPO / 'src/utility/GuiManagerDatasetRecipe.cpp'
    panel_code = panel.read_text(encoding='utf-8')
    controls = ('Button', 'SmallButton', 'InputText', 'InputInt', 'InputScalar', 'InputDouble', 'BeginCombo', 'TreeNode')
    wrappers = [f'#include "{OBSERVATION_HEADER.as_posix()}"', f'#include "{visibility_header.as_posix()}"',
                '#include <imgui_stdlib.h>', '#include <utility>', 'namespace dataset_recipe_test {']
    for name in controls:
        wrappers.append(f'template<class... Args> bool {name}(const char* label, Args&&... args) {{\n'
                        f'  return keyboard_review_test::ObserveWidget(label, ImGui::{name}(label, std::forward<Args>(args)...));\n'
                        '}')
        panel_code = panel_code.replace(f'ImGui::{name}(', f'dataset_recipe_test::{name}(')
    wrappers.append(r'''
template<class... Args> bool InputScalarN(const char* label, ImGuiDataType type, void* values,
                                         int count, Args&&... args) {
  ImGui::PushID(label);
  for (int component = 0; component < count; ++component) {
    ImGui::PushID(component);
    keyboard_review_test::widgetLabels.insert_or_assign(ImGui::GetID(""),
        std::string(label) + " [" + std::to_string(component) + "]");
    ImGui::PopID();
  }
  ImGui::PopID();
  return ImGui::InputScalarN(label, type, values, count, std::forward<Args>(args)...);
}
inline void Image(ImTextureID texture, const ImVec2& size) {
  ImGui::Image(texture, size);
  if (std::exchange(centerPreview, false)) ImGui::SetScrollHereY(0.5f);
  const auto& clip = ImGui::GetCurrentWindowRead()->ClipRect;
  const auto top = ImGui::GetItemRectMin();
  const auto bottom = ImGui::GetItemRectMax();
  if (top.x >= clip.Min.x - 0.5f && top.y >= clip.Min.y - 0.5f &&
      bottom.x <= clip.Max.x + 0.5f && bottom.y <= clip.Max.y + 0.5f)
    visiblePreviewFrame = ImGui::GetFrameCount();
}
}
''')
    panel_code = panel_code.replace('ImGui::InputScalarN(', 'dataset_recipe_test::InputScalarN(')
    panel_code = panel_code.replace('ImGui::Image(', 'dataset_recipe_test::Image(')
    panel_code = '\n'.join(wrappers) + '\n' + panel_code

    sources = (
        (application, app, 'src/CMakeFiles/VulkanSceneRenderer_Core.dir/app/Application.cpp.obj'),
        (frontend, code, f'src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/{frontend.name}.obj'),
        (panel, panel_code, f'src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/{panel.name}.obj'),
    )
    return link_probe(ninja, build, work, [compile_copy(ninja, build, work, *source) for source in sources])


class RecipeEditor(ReviewEditor):
    def __init__(self, exe, work, environment, options):
        super().__init__(exe, work, environment, options)
        self.keyboard_sequence = 0

    def keyboard(self, action, **payload):
        self.keyboard_sequence += 1
        request = self.work / f'keyboard-request-{self.keyboard_sequence}.json'
        temporary = request.with_suffix('.tmp')
        write_json(temporary, {'action': action, **payload})
        temporary.replace(request)
        response = self.work / f'keyboard-result-{self.keyboard_sequence}.json'

        def read():
            try:
                data = response.read_bytes()
                return json.loads(data) if data.endswith(b'\n') else None
            except (OSError, json.JSONDecodeError):
                return None

        state = self.wait(action, read)
        assert state['action'] == action and state['keyboardNavigation'], state
        return state

    def keys(self, *names):
        return self.keyboard('keys', keys=[VK[name] if name in VK else ord(name) for name in names])

    def focus(self, label):
        state = self.keyboard('wait', frames=3)
        for _ in range(90):
            if state.get('focusedWidget') == label and state.get('navWindow') == PANEL:
                return state
            state = self.keys('Tab')
        raise AssertionError(f'Keyboard focus never reached {label!r}. Last observation {state}')

    def enter(self, label, value):
        self.focus(label)
        # Tab can already activate an input; WantTextInput is queued for
        # the next frame. Enter on an active input would finish the edit.
        state = self.keyboard('wait', frames=2)
        if not state['wantTextInput'] and state['activeId'] != state['navId']:
            self.keys('Enter')
        focus = self.keyboard('wait', frames=2)
        assert focus['wantTextInput'] and focus['navWindow'] == PANEL, focus
        self.keys('Ctrl', 'A')
        self.keyboard('text', text=str(value))
        # A focus transition commits fields using IsItemDeactivatedAfterEdit.
        self.keys('Tab')

    def press(self, label):
        self.focus(label)
        self.keys('Enter')


def write_parts(directory):
    directory.mkdir()
    model = directory / 'assembly.gltf'
    dependencies = write_fixture(model)
    contents = json.loads(model.read_bytes())
    contents['nodes'] = [dict(name='Housing', mesh=0, translation=y_up(*FIRST.center)),
                         dict(name='Cover', mesh=0, translation=y_up(*SECOND.center))]
    contents['scenes'] = [dict(nodes=[0, 1])]
    for name in ('extensions', 'extensionsUsed', 'extensionsRequired'):
        contents.pop(name, None)
    contents['meshes'] = contents['meshes'][:1]
    contents['materials'] = contents['materials'][:1]
    write_json(model, contents)
    return model, {path: fingerprint(path) for path in (model, *dependencies)}


@contextmanager
def running_editor(exe, work, model, layer_settings):
    (layer_settings / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    environment = {**os.environ, 'VK_LAYER_SETTINGS_PATH': str(layer_settings), 'VK_LOADER_DEBUG': 'layer',
                   'VK_LOADER_LAYERS_DISABLE': '~implicit~'}
    options = ['--model', str(model), '--import-scale', '1', '--hidden', '--validation',
               '--width', '1280', '--height', '900', '--msaa', '1', '--no-taa', '--no-bloom',
               '--no-ddgi', '--no-ray-query', '--no-native-ray-cache', '--render-technique', 'deferred-raster',
               '--sky', 'plain', '--camera-position', *map(str, VIEWPORT_POSITION),
               '--camera-target', *map(str, (*VIEWPORT_POSITION[:2], -3)), '--camera-fov', str(VIEWPORT_FOV)]
    editor = RecipeEditor(exe, work, environment, options)
    try:
        yield editor
        editor.close()
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)


def verify_revision(state, expected_revision):
    assert state['build']['configuration'] == 'Release', state['build']
    if expected_revision:
        assert state['build']['revision'] == expected_revision, state['build']


def source_sample_count(state):
    return state.get('recipe', {}).get('sources', [{}])[0].get('sampleCount')


def assigned_rows(state):
    labels = state.get('labels', [])
    return labels[0].get('instances', []) if labels else []


def verify_viewport_camera(camera, extent):
    lens = camera['intrinsics']
    assert (lens['width'], lens['height']) == extent, lens
    fx = extent[1] / (2 * math.tan(math.radians(VIEWPORT_FOV / 2)))
    for key, value in (('fx', fx), ('fy', fx), ('cx', extent[0] / 2), ('cy', extent[1] / 2)):
        assert math.isclose(lens[key], value, rel_tol=1e-6), (key, lens[key], value)
    # Renderer right/up/back correspond to REP-103 -Y/+Z/-X.
    x, y, z = VIEWPORT_POSITION
    pose = camera['worldFromBase']
    for name, target in (('xyz', (-z, -x, y)), ('rpy', (0, 0, 0))):
        for pair, expected in zip(pose[name], target, strict=True):
            assert len(pair) == 2 and all(math.isclose(endpoint, expected, abs_tol=1e-6) for endpoint in pair), pose


def edit_recipe(probe, work, model, expected_revision):
    recipe = model.parent / 'capture.json'
    preview = work / 'editor-preview'
    preview.mkdir()
    camera = {'intrinsics': dict(INTRINSICS), 'worldFromBase': {
        'xyz': [[0, 0], [-0.02, 0.02], [0, 0]], 'rpy': [[0, 0]] * 3,
    }}
    with running_editor(probe, work / 'author', model, work) as editor:
        editor.command('show')
        loaded = editor.state('loaded glTF assembly', lambda state: state['canCreate'])
        verify_revision(loaded, expected_revision)
        editor.command('create')
        created = editor.state('new recipe draft', lambda state: 'recipe' in state)
        assert created['recipe']['schema'] == 'container.sensor-capture-recipe', created
        editor.command('camera', camera=camera)
        editor.state('calibrated fixture camera', lambda state: state.get('recipe', {}).get('camera') == camera)
        editor.keyboard('recipe-focus')
        first_geometry = editor.keyboard('wait', frames=3)['recipeWindow']
        assert first_geometry['visible'] and first_geometry['dock'], first_geometry
        editor.press('Use viewport camera')
        viewport = editor.state('copied viewport calibration', lambda state: state['recipe']['camera'] != camera)
        verify_viewport_camera(viewport['recipe']['camera'], (INTRINSICS['width'], INTRINSICS['height']))
        editor.command('camera', camera=camera)
        editor.state('restored fixture camera', lambda state: state['recipe']['camera'] == camera)

        editor.enter('Class ID', SHARED_CLASS)
        editor.enter('Class name', 'Machine part')
        editor.press('Add class')
        editor.state('authored taxonomy entry', lambda state: {'semanticId': SHARED_CLASS, 'name': 'Machine part'}
                     in state.get('taxonomy', {}).get('classes', []))
        for index, part in enumerate((FIRST, SECOND)):
            editor.command('pick', world=y_up(*part.center))
            editor.state(f'picked source node {index}', lambda state: state['node'] == index)
            editor.press('Assign selected')
            editor.state(f'labelled source node {index}', lambda state: len(assigned_rows(state)) == index + 1)

        editor.enter('Seed', SEED)
        editor.state('committed typed seed', lambda state: state.get('recipe', {}).get('seed') == SEED)
        before_samples = editor.command('snapshot')['recipe']['sources'][0]['sampleCount']
        samples = 2 if before_samples != 2 else 3
        editor.keyboard('window-size', size=[1020, 720])
        resized = editor.keyboard('wait', frames=6)
        resized_geometry = resized['recipeWindow']
        assert resized['nativeClientSize'] == [1020, 720] and resized_geometry['visible'], resized
        assert resized_geometry['dock'] and resized_geometry['size'] != first_geometry['size'], resized_geometry

        editor.keyboard('recipe-focus')
        editor.enter('Focal X (px)', 76)
        editor.state('typed focal length after resizing', lambda state: state['recipe']['camera']['intrinsics']['fx'] == 76)
        editor.press('Camera pose ranges')
        editor.enter('X (m) [1]', '0.02')
        editor.state('typed camera variation after resizing', lambda state:
                     state['recipe']['camera']['worldFromBase']['xyz'][0] == [0, 0.02])
        editor.enter('Samples', samples)
        editor.state('typed sample count after resizing', lambda state: source_sample_count(state) == samples)
        editor.focus('Undo')
        editor.keys('Ctrl', 'Z')
        editor.state('undo restores the prior sample count', lambda state: source_sample_count(state) == before_samples)
        editor.focus('Redo')
        editor.keys('Ctrl', 'Y')
        editor.state('redo restores the edited sample count', lambda state: source_sample_count(state) == samples)
        editor.enter('Recipe file', recipe)
        editor.press('Save')
        saved = editor.state('saved portable recipe', lambda state: recipe.is_file() and not state['busy'] and not state['dirty'])
        rows = assigned_rows(saved)
        assert {r['nodeIndex'] for r in rows} == {0, 1}, rows
        assert {r['semanticId'] for r in rows} == {SHARED_CLASS}, rows
        assert len({r['instanceId'] for r in rows}) == 2, rows

        # The incomplete edit is surfaced and can be undone without replacing
        # the file or changing the renderer preview's source asset.
        saved_fingerprint = fingerprint(recipe)
        editor.enter('Samples', 0)
        invalid = editor.state('near-field sample count validation', lambda state: bool(state['fieldError']))
        assert 'sample' in invalid['fieldError'].lower(), invalid
        assert fingerprint(recipe) == saved_fingerprint, recipe
        editor.keyboard('screenshot', path=str(work / 'invalid-sample-count.png'))
        editor.wait('inline error screenshot', lambda: (work / 'invalid-sample-count.png').is_file())
        editor.focus('Undo')
        editor.keys('Ctrl', 'Z')
        editor.state('valid sample count restored', lambda state: source_sample_count(state) == samples and not state['fieldError'])

        editor.press('Render preview')
        rendered = editor.state('native calibrated preview texture', lambda state: state['previewTexture'] and
                                state.get('previewExr') and state['previewId'].endswith(':0'))
        assert rendered['previewExtent'] == [INTRINSICS['width'], INTRINSICS['height']], rendered
        source = Path(rendered['previewExr']).parent
        for file in ('frame-00000000.exr', 'sample.json'):
            copyfile(source / file, preview / file)
        # Scroll only for the evidence image, after the keyboard workflow has
        # already produced and verified the real uploaded preview texture.
        editor.keyboard('recipe-center-preview')
        editor.wait('fully visible RGB preview',
                    lambda: editor.keyboard('wait', frames=3)['recipeWindow']['previewVisible'])
        editor.keyboard('screenshot', path=str(work / 'docked-recipe-preview.png'))
        editor.wait('docked preview screenshot', lambda: (work / 'docked-recipe-preview.png').is_file())

    with running_editor(probe, work / 'reopen', model, work) as editor:
        editor.command('show')
        editor.state('reopened assembly', lambda state: state['canCreate'])
        editor.keyboard('recipe-focus')
        editor.enter('Recipe file', recipe)
        editor.press('Open')
        reopened = editor.state('reloaded portable recipe', lambda state: state.get('recipe') == saved['recipe'] and not state['busy'])
        assert reopened['taxonomy'] == saved['taxonomy'] and reopened['labels'] == saved['labels'], reopened
        assert not reopened['dirty'] and fingerprint(recipe) == saved_fingerprint, reopened
    return recipe, preview, saved, resized['nativeDpi']


def verify_cli(build, recipe, preview, saved, work):
    cli = (build / 'ContainerCapture.exe').resolve(strict=True)
    renderer = (build / 'VulkanSceneRenderer.exe').resolve(strict=True)
    relocated = work / 'relocated package'
    copytree(recipe.parent, relocated)
    package = relocated / recipe.name
    cwd = work / 'unrelated working directory'
    cwd.mkdir()

    def invoke(action, *args):
        environment = {**os.environ, 'VK_LAYER_SETTINGS_PATH': str(work), 'VK_LOADER_DEBUG': 'layer',
                       'VK_LOADER_LAYERS_DISABLE': '~implicit~'}
        done = subprocess.run([str(cli), action, *map(str, args)], cwd=cwd,
                              env=environment,
                              capture_output=True, encoding='utf-8', errors='replace', timeout=200,
                              creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
        log = work / f'cli-{action}.log'
        log.write_text(done.stdout + done.stderr, encoding='utf-8')
        assert done.returncode == 0, (log, done.returncode, done.stderr)
        return done.stdout

    invoke('validate', package, '--renderer', renderer)
    batch = work / 'cli-capture'
    invoke('run', package, '--renderer', renderer, '--output', batch, '--validation')
    assert len(list(batch.rglob('sample.json'))) == source_sample_count(saved), batch
    shown = json.loads((preview / 'sample.json').read_bytes())
    camera = shown['camera']
    assert camera['intrinsics']['fx'] == 76 and shown['recipe']['seed'] == SEED, shown
    assert 0 < camera['worldFromBase']['xyz'][0] < 0.02, camera
    sample_id = shown['sampleId']
    replayed = json.loads(invoke('sample', batch, sample_id))
    for field in ('source', 'camera', 'sampleSeed', 'channels', 'objectPose', 'lighting', 'background'):
        assert replayed.get(field) == shown.get(field), (field, replayed, shown)
    captures = [path for path in batch.rglob('sample.json') if json.loads(path.read_bytes())['sampleId'] == sample_id]
    assert len(captures) == 1, captures
    actual = captures[0].parent / 'frame-00000000.exr'
    expected = preview / 'frame-00000000.exr'
    # Uncompressed EXR channel identity witnesses both the sampled numeric
    # inputs and the two independently visible labelled parts.
    channels = dict(CHANNELS)
    if 'N' in saved['recipe']['channels']:
        channels.update({name: 2 for name in ('N.X', 'N.Y', 'N.Z')})
    planes = read_exr(actual, expected_channels=channels)
    shown_planes = read_exr(expected, expected_channels=channels)
    observed = {(instance, semantic) for instance_row, label_row in
                zip(planes['InstanceID'], planes['ClassID'], strict=True)
                for instance, semantic in zip(instance_row, label_row, strict=True) if instance}
    assert observed == {(r['instanceId'], SHARED_CLASS) for r in assigned_rows(saved)}, observed
    for channel, plane in shown_planes.items():
        reproduced = planes[channel]
        if channels[channel] == 0:
            assert plane == reproduced, channel
        else:
            assert all(math.isclose(left, right, rel_tol=0, abs_tol=1e-6)
                       for row, other in zip(plane, reproduced, strict=True)
                       for left, right in zip(row, other, strict=True)), channel
    return sample_id, len(observed)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--expected-revision')
    parser.add_argument('--probe-exe', type=Path)
    parser.add_argument('--generate-only', action='store_true')
    args = parser.parse_args()
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='dataset-recipe-editor-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    model, originals = write_parts(work / 'portable package')
    if args.generate_only:
        return
    if os.name != 'nt':
        raise RuntimeError('The native keyboard and docking replay requires Windows')
    build = args.build_dir.resolve(strict=True)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(build, work)
    recipe, preview, saved, dpi = edit_recipe(probe, work, model, args.expected_revision)
    sample, visible_instances = verify_cli(build, recipe, preview, saved, work)
    assert {path: fingerprint(path) for path in originals} == originals, originals
    write_json(work / 'results.json', {'passed': True, 'build': saved['build'], 'nativeDpi': dpi,
                                      'sampleId': sample, 'visibleInstances': visible_instances,
                                      'semanticId': SHARED_CLASS, 'seed': SEED,
                                      'sampleCount': source_sample_count(saved),
                                      'sourceFingerprints': {path.name: receipt for path, receipt in originals.items()}})
    print('PASS docked keyboard recipe edit, history, portable reopen, and native preview/CLI channel parity', flush=True)


if __name__ == '__main__':
    main()
