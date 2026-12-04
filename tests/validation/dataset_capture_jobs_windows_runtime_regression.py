"""Exercise native capture job recovery and recorded annotation review on Windows."""

import argparse
from contextlib import contextmanager
import json
import math
import os
from pathlib import Path
from shutil import copyfile
import subprocess
import sys
from tempfile import mkdtemp

from bim_sensor_camera_runtime_regression import read_exr, write_json
from dataset_recipe_editor_windows_runtime_regression import RecipeEditor, verify_revision
from gltf_sensor_camera_runtime_regression import (
    CHANNELS, FIRST, NORMAL_CHANNELS, OCCLUDER, fingerprint, pixel_hit, pose_matrix, write_fixture, write_sidecar,
)
from keyboard_review_windows_runtime_regression import OBSERVATION_HEADER, PROBE_HEADER, compile_copy, replace_once
from review_project_windows_runtime_regression import REPO, link_probe, release_ninja, verify_validation
from sensor_capture_recipe_regression import stage_recipe


JOBS, REVIEW = 'Capture Jobs', 'Dataset Review'
REVIEW_CHANNELS = ('RGB', 'Depth', 'Class ID', 'Instance ID', 'Normals')

SNAPSHOT = r'''
  static unsigned jobProbeSequence = 1;
  std::ifstream jobProbeInput("project-request-" + std::to_string(jobProbeSequence) + ".json");
  const bool jobProbe = jobProbeInput.is_open();
  std::string action, probeError;
  if (jobProbe) {
    try {
      action = nlohmann::json::parse(jobProbeInput).at("action").get<std::string>();
      if (action == "show-jobs") gui.setCaptureJobsVisible(true);
      else if (action != "snapshot") throw std::invalid_argument("Unrecognized job probe command");
    } catch (const std::exception& error) { probeError = error.what(); }
  }
  const auto reply = [&]() noexcept {
    if (!jobProbe) return;
    try {
      using Json = nlohmann::json;
      const auto& view = gui.datasetCaptureState();
      Json data{{"action", action}, {"error", probeError}, {"build", rendererBuildMetadata()},
                {"phase", view.jobPhase}, {"jobStatus", view.jobStatus}, {"running", view.running},
                {"current", view.currentSample}, {"total", view.total}, {"completed", view.completed},
                {"canResume", view.canResume}, {"output", util::pathToUtf8(view.output)},
                {"frameCount", view.frameCount}, {"selected", view.selectedFrame},
                {"reviewStatus", view.reviewStatus}, {"annotationsStatus", view.annotationsStatus},
                {"fromBatch", view.reviewFromBatch}, {"channel", static_cast<int>(view.channel)},
                {"texture", view.imageTextureId}, {"mask", view.maskTextureId},
                {"sample", view.frame ? view.frame->sampleId : ""},
                {"split", view.frame ? Json(view.frame->split) : Json(nullptr)},
                {"boxes", view.overlays ? Json(view.overlays->boxes.size()) : Json(nullptr)}};
      std::ofstream out("project-response-" + std::to_string(jobProbeSequence++) + ".json", std::ios::binary);
      out << data.dump() << '\n';
    } catch (...) { /* The test reports an absent receipt with the native log. */ }
  };
  struct JobProbeReplyOnReturn {
    const decltype(reply)& send;
    ~JobProbeReplyOnReturn() { send(); }
  } jobProbeReplyOnReturn{reply};
'''

OBSERVATION = r'''#pragma once
#include <nlohmann/json.hpp>
namespace capture_job_test {
inline nlohmann::json canvas, probe;
inline int canvasFrame{}, probeFrame{}, listFrame{}, listRows{};
inline bool center{};
inline float scale{};
}
'''


def build_probe(build, work):
    ninja = release_ninja(build)
    observation = work / 'capture_job_observation.h'
    observation.write_text(OBSERVATION, encoding='utf-8')
    private = work / 'capture_job_keyboard.h'
    keyboard = replace_once(PROBE_HEADER.read_text(encoding='utf-8'),
                            '#include "windows_keyboard_review_observation.h"',
                            f'#include "{OBSERVATION_HEADER.as_posix()}"\n#include "{observation.as_posix()}"')
    keyboard = replace_once(keyboard, '    } else if (action_ == "diagnostics-size") {', r'''
    } else if (action_ == "panel-focus") {
      ImGui::SetWindowFocus(command_->at("panel").get<std::string>().c_str());
    } else if (action_ == "center-review") {
      capture_job_test::center = true;
      if (command_->contains("scale")) capture_job_test::scale = command_->at("scale").get<float>();
    } else if (action_ == "diagnostics-size") {''')
    keyboard = replace_once(keyboard, '      result["frame"] = context->FrameCount;', r'''
      if (auto* panel = ImGui::FindWindowByName("Dataset Review"))
        result["reviewDock"] = {panel->DockId, panel->Size.x, panel->Size.y};
      if (capture_job_test::canvasFrame == context->FrameCount) result["canvas"] = capture_job_test::canvas;
      if (capture_job_test::probeFrame == context->FrameCount) result["pixelProbe"] = capture_job_test::probe;
      if (capture_job_test::listFrame == context->FrameCount) result["frameListRows"] = capture_job_test::listRows;
      result["frame"] = context->FrameCount;''')
    private.write_text(keyboard, encoding='utf-8')

    app_path = REPO / 'src/app/Application.cpp'
    app = replace_once(app_path.read_text(encoding='utf-8'), '#include <dwmapi.h>',
                       f'#include <dwmapi.h>\n#include "{private.as_posix()}"')
    app = replace_once(app, '  uint64_t captureTick = 0;\n  while (!window_->shouldClose()) {',
                       '  uint64_t captureTick = 0;\n  keyboard_review_test::Playback playback;\n'
                       '  while (!window_->shouldClose()) {')
    app = replace_once(app, '    window_->pollEvents();\n    renderer_->processInput(dt);',
                       '    window_->pollEvents();\n    playback.beforeFrame(window_->getNativeWindow(), *renderer_);\n'
                       '    renderer_->processInput(dt);')
    app = replace_once(app, '    renderer_->drawFrame(framebufferResized_);\n'
                       '    if (renderer_->gfxCaptureComplete()) break;',
                       '    renderer_->drawFrame(framebufferResized_);\n'
                       '    playback.afterFrame(window_->getNativeWindow(), *renderer_);\n'
                       '    if (renderer_->gfxCaptureComplete()) break;')

    frontend = REPO / 'src/renderer/core/RendererFrontendDatasetCapture.cpp'
    code = ('#include "Container/renderer/core/RendererBuildMetadata.h"\n#include <fstream>\n' +
            frontend.read_text(encoding='utf-8'))
    context = '  auto requests = gui.consumeDatasetCaptureRequests();'
    code = replace_once(code, context, context + '\n' + SNAPSHOT)

    panel = REPO / 'src/utility/GuiManagerDatasetCapture.cpp'
    controls = ('Button', 'InputText', 'InputScalar', 'BeginCombo', 'Selectable', 'TreeNode', 'Checkbox')
    content = panel.read_text(encoding='utf-8')
    wrappers = [f'#include "{OBSERVATION_HEADER.as_posix()}"', f'#include "{observation.as_posix()}"',
                '#include <imgui_stdlib.h>', '#include <utility>', 'namespace capture_job_test {']
    for name in controls:
        wrappers.append(f'template<class... Arg> bool {name}(const char* label, Arg&&... arg) {{\n'
                        f'  return keyboard_review_test::ObserveNativeWidget(label, ImGui::{name}(label, '
                        'std::forward<Arg>(arg)...));\n}')
        content = content.replace(f'ImGui::{name}(', f'capture_job_test::{name}(')
    content = '\n'.join([*wrappers, '}', content])
    content = replace_once(content, '    clipper.Begin(static_cast<int>(state.frameCount));', r'''
    clipper.Begin(static_cast<int>(state.frameCount));
    capture_job_test::listFrame = ImGui::GetFrameCount();
    capture_job_test::listRows = 0;''')
    content = replace_once(content, '        const auto ordinal = static_cast<uint32_t>(i);', r'''
        const auto ordinal = static_cast<uint32_t>(i);
        ++capture_job_test::listRows;''')
    content = replace_once(content, '  ImGui::InvisibleButton("Probe image pixel", size);', r'''
  ImGui::InvisibleButton("Probe image pixel", size);
  if (std::exchange(capture_job_test::center, false)) ImGui::SetScrollHereY(0.5f);
  const auto origin = ImGui::GetMainViewport()->Pos;
  const auto min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
  const auto clip = ImGui::GetCurrentWindowRead()->ClipRect;
  capture_job_test::canvasFrame = ImGui::GetFrameCount();
  capture_job_test::canvas = {{"edges", {min.x - origin.x, min.y - origin.y, max.x - origin.x, max.y - origin.y}},
      {"visible", min.x >= clip.Min.x - .5f && min.y >= clip.Min.y - .5f &&
                  max.x <= clip.Max.x + .5f && max.y <= clip.Max.y + .5f},
      {"grid", {frame.width, frame.height}}, {"scale", dpi},
      {"screenBoxes", nlohmann::json::array()}};''')
    content = replace_once(content, '    draw->AddImage(static_cast<ImTextureID>(state.maskTextureId), rect.min, rect.max);', r'''
  {
    draw->AddImage(static_cast<ImTextureID>(state.maskTextureId), rect.min, rect.max);
    capture_job_test::canvas["maskEdges"] = capture_job_test::canvas["edges"];
  }''')
    content = replace_once(content, '      if (!ImGui::IsRectVisible(topLeft, bottomRight)) continue;', r'''
      if (!ImGui::IsRectVisible(topLeft, bottomRight)) continue;
      capture_job_test::canvas["screenBoxes"].push_back({box.instanceId,
          topLeft.x - origin.x, topLeft.y - origin.y, bottomRight.x - origin.x, bottomRight.y - origin.y});''')
    content = replace_once(content, '  if (panel.probe) probeValue(frame, *panel.probe);', r'''
  if (panel.probe) {
    probeValue(frame, *panel.probe);
    const auto index = static_cast<std::size_t>((*panel.probe)[1]) * frame.width + (*panel.probe)[0];
    capture_job_test::probeFrame = ImGui::GetFrameCount();
    capture_job_test::probe = {{"xy", *panel.probe}, {"sample", frame.sampleId},
        {"instanceId", frame.instanceIds[index]}, {"classId", frame.classIds[index]},
        {"depth", frame.depth[index]}, {"missingDepth", frame.missingDepth[index]}};
  }''')
    content = replace_once(content, '  if (datasetReviewVisible_) {', r'''
  if (datasetReviewVisible_) {
    // Scale only the private review panel where there is one physical monitor.
    // The production panel, image geometry, draw calls, and input are unchanged.
    const auto saved = ImGui::GetStyle();
    if (capture_job_test::scale > 0) {
      ImGui::GetStyle().ScaleAllSizes(capture_job_test::scale / saved.FontScaleDpi);
      ImGui::GetStyle().FontScaleDpi = capture_job_test::scale;
    }''')
    anchor = '      drawReview(datasetCaptureState_, panel, datasetCaptureRequests_);\n    }\n    ImGui::End();'
    content = replace_once(content, anchor, anchor + '\n    ImGui::GetStyle() = saved;')
    gui = REPO / 'src/utility/GuiManager.cpp'
    gui_code = replace_once(gui.read_text(encoding='utf-8'), '  ImGui::NewFrame();',
                            '  keyboard_review_test::ApplyReplayMousePosition();\n  ImGui::NewFrame();')
    gui_code = f'#include "{OBSERVATION_HEADER.as_posix()}"\n' + gui_code
    copies = (
        (app_path, app, 'src/CMakeFiles/VulkanSceneRenderer_Core.dir/app/Application.cpp.obj'),
        (frontend, code, f'src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/{frontend.name}.obj'),
        (panel, content, f'src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/{panel.name}.obj'),
        (gui, gui_code, f'src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/{gui.name}.obj'),
    )
    return link_probe(ninja, build, work, [compile_copy(ninja, build, work, *copy) for copy in copies])


class CaptureEditor(RecipeEditor):
    def focus(self, label, panel=None, reverse=False):
        state = self.keyboard('wait', frames=3)
        for _ in range(60):
            if state.get('focusedWidget') == label and (not panel or state.get('navWindow') == panel):
                return state
            state = self.keys('Shift', 'Tab') if reverse else self.keys('Tab')
        raise AssertionError(f'Native keyboard focus never reached {label!r}: {state}')

    def enter(self, label, value, panel=None, commit='Tab', reverse=False):
        self.focus(label, panel, reverse)
        state = self.keyboard('wait', frames=2)
        if not state['wantTextInput'] and state['activeId'] != state['navId']:
            self.keys('Enter')
        active = self.keyboard('wait', frames=2)
        assert active['wantTextInput'] and (not panel or active['navWindow'] == panel), active
        self.keys('Ctrl', 'A')
        self.keyboard('text', text=str(value))
        self.keys(commit)

    def press(self, label, panel=None):
        self.focus(label, panel)
        self.keys('Enter')

    def click_widget(self, label):
        state = self.keyboard('wait', frames=5)
        self.keyboard('click', position=[round(value) for value in state['nativeWidgets'][label]])

    def capture(self, name):
        path = self.work / name
        self.keyboard('screenshot', path=str(path))
        self.wait(name, lambda: path.exists() and path.stat().st_size > 0)
        return path

    def close(self):
        self.keyboard('close')
        assert self.process.wait(60) == 0, self.log
        verify_validation(self.log)

    def image(self):
        self.keyboard('center-review')

        def shown():
            state = self.keyboard('wait', frames=3)
            return state if state.get('canvas', {}).get('visible') else None

        return self.wait('fully visible review image', shown, timeout=15)

    def job_state(self, label, accept, timeout=150):
        def sample():
            state = self.command('snapshot')
            if state['phase'] == 'failed':
                raise AssertionError(f'Native capture failed: {state}')
            return state if accept(state) else None

        return self.wait(label, sample, timeout)


@contextmanager
def editor_session(exe, work, settings):
    env = {**os.environ, 'VK_LAYER_SETTINGS_PATH': str(settings), 'VK_LOADER_DEBUG': 'layer',
           'VK_LOADER_LAYERS_DISABLE': '~implicit~'}
    arguments = ['--hidden', '--validation', '--width', '1280', '--height', '900', '--msaa', '1',
                 '--no-taa', '--no-bloom', '--no-ddgi', '--no-ray-query', '--no-native-ray-cache',
                 '--render-technique', 'deferred-raster', '--sky', 'plain']
    editor = CaptureEditor(exe, work, env, arguments)
    try:
        yield editor
        editor.close()
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)


def make_recipe(parent):
    path, recipe = stage_recipe(parent)
    source = recipe['sources'][0]
    source.update(sampleCount=6, materialVariants=[-1])
    source.pop('objectPoses')
    recipe['appearance']['backgrounds'] = [[0.08, 0.1, 0.15]]
    recipe['camera']['worldFromBase'] = {'xyz': [[0, 0]] * 3, 'rpy': [[0, 0]] * 3}
    model = parent / 'assets/empty.gltf'
    labels = model.with_suffix('.labels.json')
    dependencies = write_fixture(model)
    gltf = json.loads(model.read_bytes())
    for node in gltf['nodes']:
        xyz = node.setdefault('translation', [0, 0, 0])
        xyz[0] += 100
    write_json(model, gltf)
    write_sidecar(labels, model, dependencies)
    recipe['sources'].append({**source, 'id': 'z-empty', 'group': 'empty', 'asset': 'assets/empty.gltf',
                              'labels': 'assets/empty.labels.json', 'sampleCount': 1})
    recipe['splits']['empty'] = 'test'
    write_json(path, recipe)
    return path, sum(item['sampleCount'] for item in recipe['sources'])


def invoke(work, name, *command):
    result = subprocess.run([*map(str, command)], cwd=work, capture_output=True, timeout=140,
                            creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    log = work / f'{name}.log'
    log.write_bytes(result.stdout + result.stderr)
    assert result.returncode == 0, log
    return result.stdout


def prefix_outputs(work, cli, batch, suffix):
    state = json.loads(invoke(work, f'inspect-{suffix}', cli, 'inspect', batch, '--samples'))
    complete = [row for row in state['samples'] if row['state'] == 'complete']
    receipts = {}
    for row in complete:
        directory = batch / row['path']
        receipts[row['id']] = (directory, {entry.name: fingerprint(entry) for entry in directory.iterdir()})
    return state, receipts


def checked_pixels(sample):
    planes = read_exr(sample / 'frame-00000000.exr', expected_channels=CHANNELS | dict.fromkeys(NORMAL_CHANNELS, 2))
    pose = pose_matrix(((0, 0, 0), 0))
    points = {}
    for y, row in enumerate(planes['Z']):
        for x, depth in enumerate(row):
            instance = planes['InstanceID'][y][x]
            actual = {'xy': [x, y], 'classId': planes['ClassID'][y][x], 'instanceId': instance, 'depth': depth}
            nearest, _ = pixel_hit(x + .5, y + .5, pose)
            if instance == FIRST.ids[0] and nearest is FIRST:
                points['visible'] = actual
            if instance == 0 and nearest is OCCLUDER and math.isclose(depth, 1.8, abs_tol=.001):
                if pixel_hit(x + .5, y + .5, pose, include_occluder=False)[0] is FIRST:
                    points['occluded'] = actual
    assert set(points) == {'visible', 'occluded'}, points
    return points


def verify_probe(editor, image, target, sample):
    canvas = image['canvas']
    x0, y0, x1, y1 = canvas['edges']
    width, height = canvas['grid']
    x, y = target['xy']
    clicked = editor.keyboard('click', position=[round(x0 + (x + .5) * (x1 - x0) / width),
                                                  round(y0 + (y + .5) * (y1 - y0) / height)])
    probe = clicked['pixelProbe']
    assert probe['sample'] == sample and not probe['missingDepth'], probe
    assert {key: probe[key] for key in ('xy', 'classId', 'instanceId')} == {
        key: target[key] for key in ('xy', 'classId', 'instanceId')}, probe
    assert math.isclose(probe['depth'], target['depth'], abs_tol=1e-6), (probe, target)
    return probe


def export_sample(work, directory, name, *options):
    output = work / name
    invoke(work, name, sys.executable, '-B', REPO / 'tools/export_sensor_annotations.py',
           '--dataset', directory, '--output', output, *options)
    index = json.loads((output / 'export.json').read_bytes())
    annotations = [item for split in index['splits'].values() for item in
                   json.loads((output / split['coco']).read_bytes())['annotations']]
    return output, annotations


def verify_edges(image, annotations):
    canvas = image['canvas']
    x0, y0, x1, y1 = canvas['edges']
    width, height = canvas['grid']
    assert canvas['maskEdges'] == canvas['edges'], canvas
    actual = {instance: (left, top, right, bottom) for instance, left, top, right, bottom in canvas['screenBoxes']}
    assert actual.keys() == {row['instance_id'] for row in annotations}, actual
    for row in annotations:
        x, y, w, h = row['bbox']
        expected = (x0 + x * (x1 - x0) / width, y0 + y * (y1 - y0) / height,
                    x0 + (x + w) * (x1 - x0) / width, y0 + (y + h) * (y1 - y0) / height)
        assert all(math.isclose(a, b, abs_tol=.015) for a, b in zip(actual[row['instance_id']], expected)), row


def review_partial_split(editor, work, source, points):
    recording = work / 'partial-split-recording'
    recording.mkdir()
    manifest = json.loads((source / 'dataset.json').read_bytes())
    write_json(recording / 'dataset.json', {**manifest, 'frameCount': 2, 'splits': {'train': [0]}})
    copyfile(source / 'labels.json', recording / 'labels.json')
    metadata = json.loads((source / 'frame-00000000.json').read_bytes())
    metadata.pop('split', None)
    for ordinal in range(2):
        stem = f'frame-{ordinal:08d}'
        write_json(recording / f'{stem}.json', {**metadata, 'sampleIndex': ordinal})
        copyfile(source / 'frame-00000000.exr', recording / f'{stem}.exr')
    external_splits = work / 'external-splits.json'
    write_json(external_splits, {'validation': [1]})
    labels, _ = export_sample(work, recording, 'partial-split-annotations', '--splits', external_splits)

    editor.keyboard('panel-focus', panel=REVIEW)
    editor.enter('##RecordingPath', recording, REVIEW, commit='Enter')
    editor.state('recorded train frame opens', lambda state:
                 not state['fromBatch'] and state['frameCount'] == 2 and state['selected'] == 0
                 and state['split'] == 'train' and state['texture'] and not state['reviewStatus'])
    editor.enter('Frame', 2, REVIEW, commit='Enter')
    raw = editor.state('unassigned second frame opens without annotations', lambda state:
                       state['selected'] == 1 and state['sample'] == 'frame-00000001' and state['split'] == ''
                       and state['texture'] and not state['mask'] and not state['reviewStatus'])
    editor.enter('##AnnotationPath', labels, REVIEW, reverse=True)
    editor.press('Load export', REVIEW)
    samples = {}
    for split, index, recorded_split in (('val', 1, ''), ('train', 0, 'train')):
        if index == 0:
            editor.enter('Frame', 1, REVIEW, commit='Enter')
        stem = f'frame-{index:08d}'
        coco = json.loads((labels / 'annotations' / f'instances_{split}.json').read_bytes())
        image, = coco['images']
        assert image['file_name'] == f'images/{split}/{stem}.png' and image['sample_index'] == index, image
        annotations = coco['annotations']
        assert annotations, coco
        editor.state(f'{split} overlay for {stem}', lambda state:
                     state['sample'] == stem and state['split'] == recorded_split and state['mask']
                     and state['boxes'] == len(annotations) and not state['annotationsStatus'])
        canvas = editor.image()
        verify_edges(canvas, annotations)
        samples[split] = {name: verify_probe(editor, canvas, pixel, stem) for name, pixel in points.items()}
    return {'unassigned': raw, 'pixelsByExportSplit': samples}


def verify_long_recording(editor, work, source):
    directory = work / 'long-recording'
    directory.mkdir()
    count = 1024
    manifest = json.loads((source / 'dataset.json').read_bytes())
    manifest['frameCount'] = count
    manifest.pop('splits', None)
    write_json(directory / 'dataset.json', manifest)
    copyfile(source / 'labels.json', directory / 'labels.json')
    metadata = json.loads((source / 'frame-00000000.json').read_bytes())
    raster = source / 'frame-00000000.exr'
    hardlinks = True
    for ordinal in range(count):
        stem = f'frame-{ordinal:08d}'
        # All rows are valid recorded frames. Link the small immutable raster
        # where supported, with local copies on filesystems without hardlinks.
        image = directory / f'{stem}.exr'
        if hardlinks:
            try:
                os.link(raster, image)
            except OSError:
                hardlinks = False
        if not hardlinks:
            copyfile(raster, image)
        write_json(directory / f'{stem}.json', {**metadata, 'sampleIndex': ordinal})
    editor.keyboard('panel-focus', panel=REVIEW)
    editor.enter('##RecordingPath', directory, REVIEW, commit='Enter')
    editor.state('long standalone recording opened', lambda state:
                 not state['fromBatch'] and state['frameCount'] == count and state['texture'])
    editor.press('Frame list', REVIEW)
    open_list = editor.keyboard('wait', frames=4)
    if not open_list.get('frameListRows'):
        position = [round(value) for value in open_list['nativeWidgets']['Frame list']]
        editor.keyboard('wheel', position=position, delta=-4)
    list_rows = editor.wait('visible subset of recorded frames',
                            lambda: editor.keyboard('wait', frames=3).get('frameListRows'), timeout=10)
    assert 0 < list_rows <= 12, list_rows
    editor.keyboard('panel-focus', panel=REVIEW)
    editor.enter('Frame', count, REVIEW, commit='Enter', reverse=True)
    editor.state('jump to last recorded frame', lambda state:
                 state['selected'] == count - 1 and state['sample'] == f'frame-{count - 1:08d}' and state['texture'])
    return {'frameCount': count, 'rowsSubmitted': list_rows}


def review_frames(editor, work, completed):
    first, empty = (completed[name][0] for name in ('part:0', 'z-empty:0'))
    labels, annotations = export_sample(work, first, 'visible-annotations')
    empty_labels, empty_annotations = export_sample(work, empty, 'empty-annotations')
    assert annotations and not empty_annotations, (annotations, empty_annotations)
    points = checked_pixels(first)
    editor.press('Review frames', JOBS)
    editor.state('first recorded texture', lambda state: state['fromBatch'] and state['sample'] == 'part:0' and state['texture'])
    editor.keyboard('panel-focus', panel=REVIEW)
    editor.enter('##AnnotationPath', labels, REVIEW)
    editor.press('Load export', REVIEW)
    editor.state('matching mask and boxes', lambda state: state['mask'] and state['boxes'] == len(annotations))
    large = editor.image()
    assert large['reviewDock'][0] and large['canvas']['scale'] == large['styleScale'], large
    verify_edges(large, annotations)
    witnesses = {name: verify_probe(editor, large, pixel, 'part:0') for name, pixel in points.items()}
    editor.capture('review-native-dpi.png')

    editor.keyboard('window-size', size=[1020, 720])
    editor.keyboard('center-review', scale=1 if large['styleScale'] != 1 else 1.5)
    small = editor.image()
    assert small['nativeClientSize'] == [1020, 720] and small['reviewDock'][0] == large['reviewDock'][0], small
    assert small['reviewDock'][1:] != large['reviewDock'][1:] and small['canvas']['scale'] != large['canvas']['scale'], small
    verify_edges(small, annotations)
    for name, pixel in points.items():
        assert verify_probe(editor, small, pixel, 'part:0') == witnesses[name]
    editor.capture('review-resized-logical-dpi.png')

    # Keyboard access remains usable after pointer probing and a native resize.
    editor.keyboard('panel-focus', panel=REVIEW)
    for index, channel in enumerate(REVIEW_CHANNELS[1:], 1):
        editor.press('Channel', REVIEW)
        editor.press(channel)
        editor.state(f'{channel} texture', lambda state: state['channel'] == index and state['texture'])
    editor.enter('X (px)', 0, REVIEW)
    editor.enter('Y (px)', 0, REVIEW)
    assert editor.keyboard('wait', frames=3)['pixelProbe']['xy'] == [0, 0]

    editor.enter('Frame', len(completed), REVIEW, commit='Enter')
    editor.state('empty frame selected by keyboard', lambda state: state['sample'] == 'z-empty:0' and state['texture'])
    editor.enter('##AnnotationPath', empty_labels, REVIEW)
    editor.press('Load export', REVIEW)
    editor.state('empty export loaded without a failure', lambda state: state['boxes'] == 0 and not state['annotationsStatus'])
    empty_image = editor.image()
    assert not empty_image['canvas']['screenBoxes'], empty_image
    empty_pixel = verify_probe(editor, empty_image, {'xy': [15, 15], 'classId': 0, 'instanceId': 0, 'depth': 0}, 'z-empty:0')
    editor.capture('review-empty-frame.png')
    partial_split = review_partial_split(editor, work, first, points)
    return {'nativeDpi': large['nativeDpi'], 'reviewSizes': [large['reviewDock'][1:], small['reviewDock'][1:]],
            'reviewScales': [large['canvas']['scale'], small['canvas']['scale']], 'pixels': witnesses, 'empty': empty_pixel,
            'longRecording': verify_long_recording(editor, work, first), 'partialSplit': partial_split}


def exercise(probe, build, work, recipe, total, expected_revision):
    cli, batch = build / 'ContainerCapture.exe', work / 'out'
    (work / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    with editor_session(probe, work / 'capture', work) as editor:
        shown = editor.command('show-jobs')
        verify_revision(shown, expected_revision)
        editor.keyboard('panel-focus', panel=JOBS)
        editor.click_widget('##CaptureRecipePath')
        editor.enter('##CaptureRecipePath', recipe, JOBS)
        editor.enter('##CaptureOutputPath', batch, JOBS)
        editor.press('Start', JOBS)
        editor.job_state('at least one checkpoint before cancellation', lambda state:
                         state['phase'] == 'running' and state['completed'] > 0 and state['current'])
        editor.press('Cancel', JOBS)
        cancelled = editor.job_state('safe cancellation after drain', lambda state:
                                     state['phase'] == 'cancelled' and state['canResume'] and not state['running'])
        assert cancelled['canResume'] and 0 < cancelled['completed'] < total, cancelled
        editor.capture('capture-cancelled.png')
    _, before = prefix_outputs(work, cli, batch, 'cancelled')
    assert len(before) == cancelled['completed']

    with editor_session(probe, work / 'restart', work) as editor:
        editor.command('show-jobs')
        editor.keyboard('panel-focus', panel=JOBS)
        editor.click_widget('##CaptureOutputPath')
        editor.enter('##CaptureOutputPath', batch, JOBS)
        editor.press('Open batch', JOBS)
        reopened = editor.state('recovered checkpoint in fresh process', lambda state: state['phase'] == 'cancelled' and state['canResume'])
        assert reopened['completed'] == len(before) and Path(reopened['output']) == batch, reopened
        editor.enter('##CaptureRecipePath', recipe, JOBS)
        editor.press('Resume', JOBS)
        finished = editor.job_state('resumed to completion', lambda state: state['phase'] == 'complete', timeout=240)
        assert finished['completed'] == total, finished
        inspect, after = prefix_outputs(work, cli, batch, 'resumed')
        assert len(after) == total and inspect['progress']['state'] == 'complete', inspect
        assert {k: after[k] for k in before} == before, 'Published samples changed during resume'
        report = review_frames(editor, work, after)
    write_json(work / 'results.json', {'passed': True, 'build': shown['build'], 'committedWhenCancelled': len(before),
                                      'total': total, **report})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--expected-revision')
    parser.add_argument('--probe-exe', type=Path)
    parser.add_argument('--generate-only', action='store_true')
    args = parser.parse_args()
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='capture-jobs-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    recipe, total = make_recipe(work / 'recipe')
    if args.generate_only:
        return
    if os.name != 'nt':
        raise RuntimeError('This replay uses a native Windows renderer')
    build = args.build_dir.resolve(strict=True)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(build, work)
    exercise(probe, build, work, recipe, total, args.expected_revision)
    print('PASS native capture job cancel/reopen/resume, recorded overlays and pixel probes', flush=True)


if __name__ == '__main__':
    main()
