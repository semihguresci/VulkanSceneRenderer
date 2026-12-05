"""Author typed equipment bindings and compare the native BIM view with the twin CLI."""

import argparse
from contextlib import contextmanager, nullcontext
import json
import os
from pathlib import Path
from shutil import copyfile
import subprocess
from tempfile import mkdtemp
import time

from bim_sensor_camera_runtime_regression import write_json
from dataset_capture_jobs_windows_runtime_regression import CaptureEditor
from dataset_recipe_editor_windows_runtime_regression import verify_revision
from gltf_sensor_camera_runtime_regression import fingerprint
from keyboard_review_windows_runtime_regression import OBSERVATION_HEADER, PROBE_HEADER, compile_copy, replace_once
from review_project_windows_runtime_regression import REPO, link_probe, release_ninja


PANEL = 'BIM Equipment'
NAMESPACE = 'bim-equipment'
CLOCK = 'gateway-monotonic'
SOURCE = 'fixture:door-controller'
GUID = 'door-guid'
PRESSURE, CONTACT = 'pressure', 'contact'
INITIAL, BAD, MISSING, STALE, RECOVERED = (1_000_000_000, 1_500_000_000, 2_000_000_000,
                                        4_500_000_000, 5_000_000_000)
LAG = 10_000_000
FIXTURES = REPO / 'tests/fixtures/robotics'

SNAPSHOT = r'''
  static unsigned equipmentProbeSequence = 1;
  std::ifstream equipmentProbeInput("project-request-" + std::to_string(equipmentProbeSequence) + ".json");
  const bool equipmentProbe = equipmentProbeInput.is_open();
  std::string action, probeError;
  if (equipmentProbe) {
    try {
      const auto request = nlohmann::json::parse(equipmentProbeInput);
      action = request.at("action").get<std::string>();
      if (action == "show-equipment") gui.setBimEquipmentVisible(true);
      else if (action == "pick-door") {
        if (!subs_.bimManager) throw std::invalid_argument("No active BIM model");
        const auto elements = subs_.bimManager->elementMetadata();
        const auto selected = std::ranges::find_if(elements, [](const auto& element) { return element.guid == "door-guid"; });
        if (selected == elements.end()) throw std::invalid_argument("Fixture door is not loaded");
        selectBimObject((*selected).objectIndex);
      } else if (action == "set-cursor") {
        if (!bimTwin_) throw std::invalid_argument("No BIM twin replay to sample");
        bimTwin_->playing = false;
        bimTwin_->followLatest = false;
        seekBimTwinReplay(request.at("time").get<uint64_t>());
      } else if (action != "snapshot") throw std::invalid_argument("Unrecognized equipment probe command");
    } catch (const std::exception& error) { probeError = error.what(); }
  }
  const auto reply = [&]() noexcept {
    if (!equipmentProbe) return;
    try {
      using Json = nlohmann::json;
      const auto& view = gui.bimEquipmentState();
      Json data{{"action", action}, {"error", probeError}, {"build", rendererBuildMetadata()},
                {"status", view.status}, {"recordingStatus", view.recordingStatus}, {"busy", view.busy},
                {"dirty", view.dirty}, {"bindingsPath", util::pathToUtf8(view.bindingsPath)},
                {"recordingPath", util::pathToUtf8(view.recordingPath)}, {"following", view.following},
                {"clock", view.clockId}, {"sourceNamespace", view.sourceNamespace},
                {"time", view.sampleTimestampNanoseconds ? Json(*view.sampleTimestampNanoseconds) : Json(nullptr)}};
      if (view.selectedAsset) data["selected"] = {{"entityId", view.selectedAsset->entityId}, {"ifcGuid", view.selectedAsset->ifcGuid}};
      data["bindings"] = Json::array();
      if (view.bindings) for (const auto& row : *view.bindings) {
        const auto& binding = row.binding;
        data["bindings"].push_back({{"source", binding.source}, {"channel", binding.channel}, {"name", binding.name},
                                    {"unit", binding.unit}, {"type", robotics::twinMeasurementTypeName(binding.type)},
                                    {"entityId", row.resolution.entityId}, {"diagnostic", row.resolution.diagnostic}});
      }
      data["readings"] = Json::array();
      if (view.readings) for (const auto& reading : *view.readings) {
        Json row{{"source", reading.source}, {"channel", reading.channel}, {"stale", reading.stale}, {"event", nullptr}};
        if (reading.event) {
          const auto& event = *reading.event;
          const auto& value = std::get<robotics::TwinEquipmentMeasurement>(event.payload);
          Json payloadValue = nullptr;
          if (const auto* number = std::get_if<double>(&value.value)) payloadValue = *number;
          else if (const auto* state = std::get_if<std::string>(&value.value)) payloadValue = *state;
          row["event"] = {{"entityId", event.entityId}, {"source", event.source}, {"kind", "equipment-measurement"},
                         {"timestampNanoseconds", event.timestampNanoseconds},
                         {"receivedTimestampNanoseconds", event.receivedTimestampNanoseconds ? Json(*event.receivedTimestampNanoseconds) : Json(nullptr)},
                         {"payload", {{"channel", value.channel}, {"name", value.name}, {"unit", value.unit},
                                      {"type", robotics::twinMeasurementTypeName(value.type)},
                                      {"quality", robotics::twinMeasurementQualityName(value.quality)}, {"value", payloadValue}}}};
        }
        data["readings"].push_back(std::move(row));
      }
      std::ofstream out("project-response-" + std::to_string(equipmentProbeSequence++) + ".json", std::ios::binary);
      out << data.dump() << '\n';
    } catch (...) { /* The replay reports a missing receipt with the renderer log. */ }
  };
  struct EquipmentProbeReplyOnReturn {
    const decltype(reply)& send;
    ~EquipmentProbeReplyOnReturn() { send(); }
  } equipmentProbeReplyOnReturn{reply};
'''

OBSERVATION = r'''#pragma once
#include <nlohmann/json.hpp>
namespace equipment_test {
inline nlohmann::json readingRows;
inline int readingFrame{};
}
'''


def build_probe(build, work):
    ninja = release_ninja(build)
    observation = work / 'equipment_observation.h'
    observation.write_text(OBSERVATION, encoding='utf-8')
    private = work / 'equipment_keyboard.h'
    keyboard = replace_once(PROBE_HEADER.read_text(encoding='utf-8'),
                            '#include "windows_keyboard_review_observation.h"',
                            f'#include "{OBSERVATION_HEADER.as_posix()}"\n#include "{observation.as_posix()}"')
    keyboard = replace_once(keyboard, '    } else if (action_ == "diagnostics-size") {', r'''
    } else if (action_ == "panel-focus") {
      ImGui::SetWindowFocus(command_->at("panel").get<std::string>().c_str());
    } else if (action_ == "diagnostics-size") {''')
    keyboard = replace_once(keyboard, '      result["frame"] = context->FrameCount;', r'''
      if (auto* panel = ImGui::FindWindowByName("BIM Equipment")) {
        result["equipmentDock"] = {panel->DockId, panel->Size.x, panel->Size.y};
      }
      if (equipment_test::readingFrame == context->FrameCount) result["displayedReadings"] = equipment_test::readingRows;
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

    frontend = REPO / 'src/renderer/core/RendererFrontendBimEquipment.cpp'
    code = ('#include "Container/renderer/core/RendererBuildMetadata.h"\n'
            '#include "Container/utility/Platform.h"\n#include <nlohmann/json.hpp>\n'
            '#include <algorithm>\n#include <fstream>\n' + frontend.read_text(encoding='utf-8'))
    anchor = '  auto& gui = *subs_.guiManager;'
    code = replace_once(code, anchor, anchor + '\n' + SNAPSHOT)

    panel = REPO / 'src/utility/GuiManagerBimEquipment.cpp'
    controls = ('Button', 'InputText', 'BeginCombo', 'Selectable', 'CollapsingHeader', 'Checkbox')
    content = panel.read_text(encoding='utf-8')
    wrappers = [f'#include "{OBSERVATION_HEADER.as_posix()}"', f'#include "{observation.as_posix()}"',
                '#include <imgui_stdlib.h>', '#include <utility>', 'namespace equipment_test {']
    for name in controls:
        wrappers.append(f'template<class... Arg> bool {name}(const char* label, Arg&&... arg) {{\n'
                        f'  return keyboard_review_test::ObserveNativeWidget(label, ImGui::{name}(label, '
                        'std::forward<Arg>(arg)...));\n}')
        content = content.replace(f'ImGui::{name}(', f'equipment_test::{name}(')
    content = '\n'.join([*wrappers, '}', content])
    anchor = '  const auto& rows = *state.readings;'
    content = replace_once(content, anchor, anchor + r'''
  equipment_test::readingRows = nlohmann::json::object();
  equipment_test::readingFrame = ImGui::GetFrameCount();''')
    anchor = '        ImGui::TextColored(quality.color, "%s", quality.label);'
    content = replace_once(content, anchor, anchor + r'''
        if (ImGui::IsItemVisible()) equipment_test::readingRows[row->channel] = {
            {"quality", quality.label}, {"value", valueText(*row)}};''')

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


@contextmanager
def editor_session(exe, work, model, layer_settings):
    env = {**os.environ, 'VK_LAYER_SETTINGS_PATH': str(layer_settings), 'VK_LOADER_DEBUG': 'layer',
           'VK_LOADER_LAYERS_DISABLE': '~implicit~'}
    arguments = ['--model', str(model), '--hidden', '--validation', '--width', '1280', '--height', '900',
                 '--msaa', '1', '--no-taa', '--no-bloom', '--no-ddgi', '--no-ray-query', '--no-native-ray-cache',
                 '--render-technique', 'deferred-raster', '--sky', 'plain',
                 '--camera-position', '3.2', '4.8', '7.2', '--camera-target', '0', '1.48', '0', '--camera-fov', '34']
    editor = CaptureEditor(exe, work, env, arguments)
    try:
        yield editor
        editor.close()
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)


def recorded_rows(include_recovery=True):
    rows = [json.loads(row) for row in (FIXTURES / 'doorway-equipment.jsonl').read_text(encoding='utf-8').splitlines()]
    return rows if include_recovery else [row for row in rows if row['timestampNanoseconds'] < RECOVERED]


def write_rows(path, rows):
    path.write_text(''.join(json.dumps(row) + '\n' for row in rows), encoding='utf-8')


def cli(work, tool, name, *arguments):
    result = subprocess.run([str(tool), *map(str, arguments)], cwd=work, capture_output=True, timeout=100,
                            creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    log = work / f'{name}.log'
    log.write_bytes(result.stdout + result.stderr)
    assert result.returncode == 0, log
    return json.loads(result.stdout)


def equipment(editor, expected_revision=None):
    shown = editor.command('show-equipment')
    verify_revision(shown, expected_revision)
    editor.command('pick-door')
    state = editor.state('selected door equipment occurrence', lambda value: value.get('selected', {}).get('ifcGuid') == GUID)
    assert state['sourceNamespace'] == NAMESPACE, state
    assert editor.keyboard('wait', frames=5)['equipmentDock'][0], state
    editor.keyboard('panel-focus', panel=PANEL)
    return state['selected']['entityId']


def clear_unit(editor):
    editor.focus('##EquipmentUnit', PANEL)
    focused = editor.keyboard('wait', frames=2)
    if not focused['wantTextInput'] and focused['activeId'] != focused['navId']:
        editor.keys('Enter')
    assert editor.keyboard('wait', frames=2)['wantTextInput']
    editor.keys('Ctrl', 'A')
    editor.keys('Backspace')
    editor.keys('Tab')


def author_bindings(editor, target, occurrence):
    editor.click_widget('##EquipmentSource')
    editor.enter('##EquipmentSource', SOURCE, PANEL)
    for channel, name in ((PRESSURE, 'Hydraulic pressure'), (CONTACT, 'Door contact')):
        editor.enter('##EquipmentChannel', channel, PANEL)
        editor.enter('##EquipmentName', name, PANEL)
        if channel == PRESSURE:
            editor.enter('##EquipmentUnit', 'kPa', PANEL)
        else:
            clear_unit(editor)
            editor.press('##EquipmentType', PANEL)
            editor.press('Discrete state')
        editor.press('Bind selected', PANEL)
        state = editor.state(f'author {channel}', lambda value:
                             any(binding['channel'] == channel for binding in value['bindings']))
        assert state['dirty'] and all(row['entityId'] == occurrence and not row['diagnostic'] for row in state['bindings']), state
    editor.enter('##EquipmentBindingsPath', target, PANEL)
    editor.press('Save bindings', PANEL)
    editor.state('atomic mapping save', lambda value: target.is_file() and not value['dirty'] and not value['busy'])
    authored = json.loads(target.read_bytes())
    assert authored['schema'] == 'container.bim-twin-equipment-bindings' and authored['version'] == 1, authored
    assert authored['sourceNamespace'] == NAMESPACE, authored
    rows = {row['channel']: row for row in authored['bindings']}
    assert rows.keys() == {PRESSURE, CONTACT}, rows
    assert rows[PRESSURE]['type'] == 'number' and rows[PRESSURE]['unit'] == 'kPa', rows
    assert rows[CONTACT]['type'] == 'state' and not rows[CONTACT].get('unit'), rows
    assert all(row['source'] == SOURCE and row['entityId'] == occurrence and row['ifcGuid'] == GUID for row in rows.values()), rows
    editor.capture('authored-equipment-bindings.png')


def open_bindings(editor, target):
    editor.click_widget('##EquipmentBindingsPath')
    editor.enter('##EquipmentBindingsPath', target, PANEL)
    editor.press('Open bindings', PANEL)
    editor.state('reopened mapping', lambda state: len(state['bindings']) == 2 and not state['busy'] and not state['dirty'])


def ingest_fixture(work, tool, model, bindings, include_recovery):
    variant = 'full' if include_recovery else 'prefix'
    feed, output = work / f'{variant}-equipment.jsonl', work / f'{variant}-telemetry.json'
    rows = recorded_rows(include_recovery)
    write_rows(feed, rows)
    receipt = cli(work, tool, f'ingest-{variant}', 'ingest', model, feed, output, NAMESPACE, CLOCK,
                  '--stale-after-ns', 2_000_000_000, '--equipment-bindings', bindings)
    assert receipt['accepted'] == len(rows) - 1 and receipt['duplicates'] == 1 and receipt['rejected'] == 0, receipt
    assert json.loads(output.read_bytes())['version'] == 5
    return output


def open_recording(editor, recording, follow=False):
    editor.press('Recording', PANEL)
    editor.enter('##EquipmentRecordingPath', recording, PANEL)
    if follow:
        editor.press('Follow JSON snapshots', PANEL)
    editor.press('Open recording', PANEL)
    editor.state('opened equipment recording', lambda state: state['clock'] == CLOCK and
                 state['following'] == follow and state['recordingPath'] and Path(state['recordingPath']) == recording)
    editor.keyboard('panel-focus', panel=PANEL)
    editor.focus('Readings', PANEL)


def verify_at_time(editor, work, cli_path, recording, occurrence, when, expectations):
    named = {INITIAL: 'zero', BAD: 'bad', MISSING: 'missing', STALE: 'stale', RECOVERED: 'recovered'}[when]
    expected = cli(work, cli_path, f'sample-{named}', 'sample', recording, when)
    events = {track['event']['payload']['channel']: (track['event'], track['stale']) for track in expected['tracks']}
    assert set(events) == {PRESSURE, CONTACT}, events
    editor.command('set-cursor', time=when)
    observed = editor.state(f'replay frame {named}', lambda state: state['time'] == when and len(state['readings']) == 2)
    readings = {reading['channel']: (reading['event'], reading['stale']) for reading in observed['readings']}
    assert readings == events, (readings, events)
    for channel, (quality, value, stale) in expectations.items():
        event, actual_stale = readings[channel]
        assert event['entityId'] == occurrence and event['source'] == SOURCE and actual_stale == stale, event
        assert event['receivedTimestampNanoseconds'] == event['timestampNanoseconds'] + LAG, event
        assert (event['payload']['quality'], event['payload']['value']) == (quality, value), event

    table = verify_displayed_readings(editor, expectations)
    if named in {'zero', 'stale', 'recovered'}:
        editor.capture(f'reading-{named}.png')
    return {'timestampNanoseconds': when, 'readings': observed['readings'], 'displayedReadings': table}


def verify_displayed_readings(editor, expectations):
    expected = {}
    for channel, (quality, value, stale) in expectations.items():
        display = '—' if value is None else f'{value:g} kPa' if isinstance(value, (int, float)) else value
        expected[channel] = {'quality': 'Stale' if stale else quality.title(), 'value': display}

    def observed_table():
        rows = editor.keyboard('wait', frames=3).get('displayedReadings', {})
        return rows if rows == expected else None

    return editor.wait(f'equipment rows drawn with {expected}', observed_table, timeout=12)


@contextmanager
def deny_snapshot_reads(path):
    import ctypes
    from ctypes import wintypes

    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    open_file = kernel.CreateFileW
    open_file.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                          wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    open_file.restype = wintypes.HANDLE
    close = kernel.CloseHandle
    close.argtypes = [wintypes.HANDLE]
    close.restype = wintypes.BOOL
    generic_read, share_delete, open_existing, normal = 0x80000000, 4, 3, 0x80
    # Allow atomic rename of the already locked file, while denying other reads.
    handle = open_file(str(path), generic_read, share_delete, None, open_existing, normal, None)
    if handle == ctypes.c_void_p(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        yield
    finally:
        if not close(handle):
            raise ctypes.WinError(ctypes.get_last_error())


def verify_follow(exe, work, model, bindings, prefix, full, *, lock_recovery=False):
    lane = 'live-locked' if lock_recovery else 'live'
    watched = work / ('watched-locked-telemetry.json' if lock_recovery else 'watched-telemetry.json')
    copyfile(prefix, watched)
    with editor_session(exe, work / lane, model, work) as editor:
        equipment(editor)
        open_bindings(editor, bindings)
        open_recording(editor, watched, follow=True)

        def pressure(state):
            return next((row['event'] for row in state['readings'] if row['channel'] == PRESSURE), None)

        outage = editor.state('live outage', lambda state: state['following'] and not state['recordingStatus'] and
                              pressure(state) and pressure(state)['payload']['quality'] == 'missing')
        pending = watched.with_suffix('.tmp')
        copyfile(full, pending)
        expected = fingerprint(pending)
        locked_error = None
        with deny_snapshot_reads(pending) if lock_recovery else nullcontext():
            pending.replace(watched)
            published = watched.stat()
            assert published.st_size == expected['byteSize'], published
            if lock_recovery:
                blocked = editor.state('locked recovery snapshot reported an open failure', lambda state:
                                       'Could not open BIM twin recording' in state['recordingStatus'])
                locked_error = blocked['recordingStatus']
                assert blocked['following'] and blocked['time'] == outage['time'], blocked
                assert [row['event'] for row in blocked['readings']] == [row['event'] for row in outage['readings']], blocked
        recovered = editor.state('live output recovered from atomic snapshot', lambda state: state['following'] and
                                 not state['recordingStatus'] and pressure(state) and
                                 pressure(state)['timestampNanoseconds'] == RECOVERED)
        event = pressure(recovered)
        assert event['payload']['value'] == 32.5 and event['receivedTimestampNanoseconds'] == RECOVERED + LAG, event
        if not lock_recovery:
            return event
        current = watched.stat()
        assert current.st_mtime_ns == published.st_mtime_ns and fingerprint(watched) == expected, watched
        return {'outageTimestampNanoseconds': outage['time'], 'followErrorWhileLocked': locked_error,
                'followErrorAfterUnlock': recovered['recordingStatus'], 'unchangedSnapshot': expected,
                'snapshotMtimeNanoseconds': published.st_mtime_ns, 'event': event}


def verify_same_metadata_follow(exe, work, model, bindings, prefix, full, occurrence, revision):
    watched = work / 'same-metadata-telemetry.json'
    outage_pending = work / 'same-metadata-outage.tmp'
    pending = watched.with_suffix('.tmp')
    outage_bytes, recovery_bytes = prefix.read_bytes(), full.read_bytes()
    size = max(len(outage_bytes), len(recovery_bytes))
    # Trailing JSON whitespace keeps both recordings valid at the same byte size.
    outage_pending.write_bytes(outage_bytes.ljust(size))
    pending.write_bytes(recovery_bytes.ljust(size))
    original, replacement = fingerprint(outage_pending), fingerprint(pending)
    assert original['byteSize'] == replacement['byteSize'] and original['sha256'] != replacement['sha256']
    initial = json.loads(outage_bytes)
    initial['events'] = [event for event in initial['events'] if event['timestampNanoseconds'] <= INITIAL]
    watched.write_text(json.dumps(initial), encoding='utf-8')
    assert watched.stat().st_size != size

    def matches(state, timestamp, expected):
        readings = {row['channel']: row for row in state['readings']}
        if (not state['following'] or state['recordingStatus'] or state['time'] != timestamp
                or set(readings) != set(expected)):
            return False
        for channel, (quality, value) in expected.items():
            event = readings[channel]['event']
            if (not event or event['entityId'] != occurrence or event['source'] != SOURCE
                    or (event['payload']['quality'], event['payload']['value']) != (quality, value)):
                return False
        return True

    with editor_session(exe, work / 'same-metadata-live', model, work) as editor:
        assert equipment(editor, revision) == occurrence
        open_bindings(editor, bindings)
        open_recording(editor, watched, follow=True)
        # Observe an update through the watcher before publishing the replacement under test.
        outage_pending.replace(watched)
        outage_readings = {PRESSURE: ('missing', None), CONTACT: ('good', 'open')}
        outage = editor.state('accepted outage snapshot', lambda state: matches(state, MISSING, outage_readings))
        assert fingerprint(watched) == original
        before = watched.stat()
        os.utime(pending, ns=(before.st_atime_ns, before.st_mtime_ns))
        pending.replace(watched)
        start = time.monotonic()
        after = watched.stat()
        assert after.st_mtime_ns == before.st_mtime_ns and fingerprint(watched) == replacement, after

        expectations = {PRESSURE: ('good', 32.5), CONTACT: ('good', 'closed')}
        last_observed = outage

        def accepted():
            nonlocal last_observed
            last_observed = editor.command('snapshot')
            return last_observed if matches(last_observed, RECOVERED, expectations) else None

        evidence = work / 'same-metadata-follow.json'
        # Eight seconds spans many of the 500 ms follow polls in the editor.
        try:
            recovered = editor.wait('new readings from equal-size and equal-mtime replacement', accepted, timeout=8)
        finally:
            write_json(evidence, {'build': outage['build'], 'original': original, 'replacement': replacement,
                                  'mtimeBeforeNs': before.st_mtime_ns, 'mtimeAfterNs': after.st_mtime_ns,
                                  'waitSeconds': time.monotonic() - start, 'initialState': outage,
                                  'lastObserved': last_observed})
        displayed = {}
        for row in recovered['readings']:
            event = row['event']
            assert event['timestampNanoseconds'] == RECOVERED, event
            assert event['receivedTimestampNanoseconds'] == RECOVERED + LAG, event
            displayed[row['channel']] = (*expectations[row['channel']], row['stale'])
        verify_displayed_readings(editor, displayed)
        editor.capture('same-metadata-recovered.png')


def exercise(exe, tool, work, model, revision, *, same_metadata_only=False):
    (work / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    bindings = work / 'equipment-bindings.json'
    original_model = fingerprint(model)
    with editor_session(exe, work / 'author', model, work) as editor:
        occurrence = equipment(editor, revision)
        author_bindings(editor, bindings, occurrence)
    original_bindings = fingerprint(bindings)
    prefix = ingest_fixture(work, tool, model, bindings, include_recovery=False)
    full = ingest_fixture(work, tool, model, bindings, include_recovery=True)
    if same_metadata_only:
        verify_same_metadata_follow(exe, work, model, bindings, prefix, full, occurrence, revision)
        assert fingerprint(model) == original_model and fingerprint(bindings) == original_bindings
        return
    results = []
    with editor_session(exe, work / 'replay', model, work) as editor:
        assert equipment(editor, revision) == occurrence
        open_bindings(editor, bindings)
        open_recording(editor, full)
        expectations = {
            INITIAL: {PRESSURE: ('good', 0, False), CONTACT: ('good', 'closed', False)},
            BAD: {PRESSURE: ('bad', 21.25, False), CONTACT: ('good', 'open', False)},
            MISSING: {PRESSURE: ('missing', None, False), CONTACT: ('good', 'open', False)},
            STALE: {PRESSURE: ('missing', None, True), CONTACT: ('good', 'open', True)},
            RECOVERED: {PRESSURE: ('good', 32.5, False), CONTACT: ('good', 'closed', False)},
        }
        for when, readings in expectations.items():
            results.append(verify_at_time(editor, work, tool, full, occurrence, when, readings))
    live = verify_follow(exe, work, model, bindings, prefix, full)
    locked = verify_follow(exe, work, model, bindings, prefix, full, lock_recovery=True)
    verify_same_metadata_follow(exe, work, model, bindings, prefix, full, occurrence, revision)
    assert fingerprint(model) == original_model and fingerprint(bindings) == original_bindings
    write_json(work / 'results.json', {'passed': True, 'revision': revision, 'model': original_model,
                                      'bindingFile': original_bindings, 'cursorChecks': results, 'liveRecovery': live,
                                      'lockedLiveRecovery': locked})


def observe_live_mqtt(editor, occurrence, stage, timestamp, expectations):
    def matches(state):
        readings = {reading['channel']: reading for reading in state['readings']}
        if not state['following'] or state['time'] != timestamp or set(readings) != set(expectations):
            return False
        for channel, (quality, value, stale) in expectations.items():
            row = readings[channel]
            event = row['event']
            if not event or (event['payload']['quality'], event['payload']['value'], row['stale']) != (
                    quality, value, stale):
                return False
        return True

    observed = editor.state(stage, matches)
    events = [row['event'] for row in observed['readings']]
    assert max(event['timestampNanoseconds'] for event in events) == timestamp, observed
    for event in events:
        assert event['entityId'] == occurrence and event['source'] == SOURCE, event
        assert event['receivedTimestampNanoseconds'] == event['timestampNanoseconds'] + LAG, event
    table = verify_displayed_readings(editor, expectations)
    editor.capture(f'{stage}.png')
    return {'timestampNanoseconds': timestamp, 'readings': observed['readings'], 'displayedReadings': table}


def exercise_mqtt(exe, tool, work, model, revision, broker_exe):
    import sys

    import paho.mqtt.client as mqtt

    import bim_twin_mqtt_broker_regression as loopback

    (work / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    bindings = FIXTURES / 'doorway-equipment-bindings.json'
    recording, adapter_config, broker_config = (work / name for name in ('mqtt-recording.json', 'mqtt.json', 'broker.conf'))
    port = loopback.free_loopback_port()
    broker_config.write_text(f'listener {port} 127.0.0.1\nallow_anonymous true\npersistence false\n', encoding='ascii')
    settings = loopback.configuration(port)
    settings['clock']['id'] = CLOCK
    write_json(adapter_config, settings)
    command = [sys.executable, '-Bu', REPO / 'tools' / 'bim_twin_mqtt.py', '--config', adapter_config,
               '--model', model, '--bindings', bindings, '--output', recording, '--tool', tool,
               '--stale-after-ns', loopback.STALE_NS, '--checkpoint-interval', '0.25', '--duration', '35']

    initial = {PRESSURE: ('good', 0, False), CONTACT: ('good', 'open', False)}
    missing = {PRESSURE: ('missing', None, False), CONTACT: ('good', 'open', False)}
    stale = {PRESSURE: ('missing', None, True), CONTACT: ('good', 'open', True)}
    recovered = {PRESSURE: ('good', 32.5, False), CONTACT: ('good', 'closed', False)}

    def publish(timestamp, values):
        with loopback.publisher(mqtt, port) as publisher:
            for channel, (quality, value, _) in values.items():
                reading = loopback.Reading(channel, value, timestamp, timestamp + LAG, quality)
                loopback.publish(publisher, reading.topic, reading.mqtt_payload())

    def wait_for_event_count(count, process):
        def reached_count():
            try:
                return len(json.loads(recording.read_bytes())['events']) == count
            except (FileNotFoundError, PermissionError):
                # Windows can temporarily deny a read during atomic publication.
                return False

        loopback.wait_for(reached_count, f'atomic MQTT checkpoint with {count} events', process=process)

    with editor_session(exe, work / 'editor', model, work) as editor:
        occurrence = equipment(editor, revision)
        open_bindings(editor, bindings)
        with loopback.broker(broker_exe, broker_config, port, work, 'broker-first') as first_broker:
            with loopback.child(command, work, 'adapter') as adapter:
                status = loopback.StatusLog(work / 'adapter.stdout.log')
                loopback.wait_for(lambda: status.count('subscribed') == 1, 'MQTT subscription', process=adapter)
                publish(INITIAL // 2, {PRESSURE: ('good', 9, False), CONTACT: ('good', 'closed', False)})
                wait_for_event_count(2, adapter)
                open_recording(editor, recording, follow=True)
                # Publish fresh values once the editor has started following the snapshot.
                publish(INITIAL, initial)
                wait_for_event_count(4, adapter)
                live = [observe_live_mqtt(editor, occurrence, 'live-baseline', INITIAL, initial)]
                publish(MISSING, {PRESSURE: missing[PRESSURE]})
                wait_for_event_count(5, adapter)
                loopback.stop_owned_process(first_broker)
                loopback.wait_for(lambda: status.count('disconnected') == 1, 'broker outage', process=adapter)
                live.append(observe_live_mqtt(editor, occurrence, 'live-outage', MISSING, stale))
                with loopback.broker(broker_exe, broker_config, port, work, 'broker-restart'):
                    loopback.wait_for(lambda: status.count('subscribed') >= 2, 'broker resubscription', process=adapter)
                    publish(RECOVERED, recovered)
                    wait_for_event_count(7, adapter)
                    live.append(observe_live_mqtt(editor, occurrence, 'live-recovered', RECOVERED, recovered))
                    assert adapter.poll() is None
                    cursors = ((INITIAL, initial), (MISSING, missing), (STALE, stale), (RECOVERED, recovered))
                    replay = [verify_at_time(editor, work, tool, recording, occurrence, timestamp, values)
                              for timestamp, values in cursors]
                    assert adapter.wait(timeout=45) == 0, work / 'adapter.stderr.log'
                    assert status.count('closed') == 1, work / 'adapter.stdout.log'
                    results = {'passed': True, 'build': editor.command('snapshot')['build'],
                               'subscriptions': status.count('subscribed'),
                               'disconnections': status.count('disconnected'), 'live': live, 'cursorChecks': replay}
    write_json(work / 'results.json', results)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--expected-revision')
    parser.add_argument('--probe-exe', type=Path)
    lane = parser.add_mutually_exclusive_group()
    lane.add_argument('--mqtt-broker', type=Path, help='Run the live editor check with a local Mosquitto executable')
    lane.add_argument('--same-metadata-follow-only', action='store_true',
                      help='Run the native follow check for a replacement with unchanged file size and mtime')
    parser.add_argument('--generate-only', action='store_true')
    args = parser.parse_args()
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='bim-equipment-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    model = work / 'doorway.ifc'
    copyfile(FIXTURES / 'doorway.ifc', model)
    if args.generate_only:
        write_rows(work / 'equipment.jsonl', recorded_rows())
        return
    if os.name != 'nt':
        raise RuntimeError('This replay uses a native Windows renderer')
    build = args.build_dir.resolve(strict=True)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(build, work)
    tool = (build / 'BimRoboticsTwin.exe').resolve(strict=True)
    if args.mqtt_broker:
        exercise_mqtt(probe, tool, work, model, args.expected_revision, args.mqtt_broker.resolve(strict=True))
        print('PASS native live MQTT editor baseline, broker outage and recovery, and exact replay', flush=True)
    elif args.same_metadata_follow_only:
        exercise(probe, tool, work, model, args.expected_revision, same_metadata_only=True)
        print('PASS native BIM equipment follows a replacement with unchanged file size and mtime', flush=True)
    else:
        exercise(probe, tool, work, model, args.expected_revision)
        print('PASS native BIM equipment authoring, persisted bindings, CLI/replay parity, and live recovery', flush=True)


if __name__ == '__main__':
    main()
