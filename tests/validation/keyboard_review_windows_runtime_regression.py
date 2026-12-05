"""Release check for the Windows keyboard-only review workflow.

Run from the Visual Studio developer shell used to build a Ninja Release
configuration on a display set to 150%. The test links a private executable
beside the normal app, using its Release libraries and compiler flags. The
private code only sends Win32 keyboard messages and observes rendered frames.
"""

import argparse
import csv
from datetime import datetime, timezone
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import subprocess
import time
from xml.etree import ElementTree


REPO = Path(__file__).resolve().parents[2]
PROBE_HEADER = Path(__file__).with_name('windows_keyboard_review_probe.h')
OBSERVATION_HEADER = Path(__file__).with_name('windows_keyboard_review_observation.h')
VK = {'Ctrl': 0x11, 'Shift': 0x10, 'Tab': 0x09, 'Enter': 0x0D,
      'Escape': 0x1B, 'Up': 0x26, 'Down': 0x28, 'Left': 0x25, 'Right': 0x27,
      'Backspace': 0x08, 'PageDown': 0x22}
IFC_GUID = '2AAAAAAAAAAAAAAAAAAAAA'
OTHER_IFC_GUID = '1AAAAAAAAAAAAAAAAAAAAA'
PROPERTY_NAME = 'ReviewCheckRating'


def replace_once(text, before, after):
    if text.count(before) != 1:
        raise RuntimeError(f'Application playback anchor changed: {before!r}')
    return text.replace(before, after)


def split_windows_tool(command):
    match = re.fullmatch(r'\s*(?:"([^"]+)"|(\S+))\s+(.*)', command, flags=re.S)
    if match is None:
        raise RuntimeError(f'Unexpected Windows tool command: {command}')
    return match[1] or match[2], match[3]


def compile_copy(ninja, build, work, original, code, target):
    copy = work / original.name
    copy.write_text(code, encoding='utf-8')
    compile_command = subprocess.check_output([ninja, '-t', 'commands', target], cwd=build, text=True)
    compiler, flags = split_windows_tool(compile_command.splitlines()[-1])
    flags = re.sub(r' /F[od](?:"[^"]*"|\S+)| /showIncludes| /FS', '', flags).rsplit(' -c ', 1)[0]
    obj = work / (original.name + '.obj')
    compile_rsp = work / (original.name + '.compile.rsp')
    compile_rsp.write_text(f'{flags} /I"{original.parent}" /Fo"{obj}" /c "{copy}"\n', encoding='utf-8')
    subprocess.run([compiler, '@' + str(compile_rsp)], check=True, cwd=build)
    return obj


def observe_diagnostics_widgets(source):
    controls = {
        'ImGui::Button(section.label)': 'section.label',
        'ImGui::BeginCombo("##DiagnosticsSection", current->label)': '"Diagnostics section"',
        'ImGui::Selectable(section.label, selected)': 'section.label',
        'ImGui::Button("Actions##DiagnosticActions")': '"Actions"',
        'ImGui::MenuItem("Copy frame report")': '"Copy frame report"',
        'ImGui::Button(paused ? "Resume live###TimingPlayback" : "Pause timing###TimingPlayback")':
            'paused ? "Resume live" : "Pause timing"',
    }
    for expression, label in controls.items():
        source = replace_once(source, expression, f'keyboard_review_test::ObserveWidget({label}, {expression})')
    snapshot = ('  const auto &telemetry = rendererDiagnosticsPausedTiming_ ? '
                '*rendererDiagnosticsPausedTiming_ : rendererTelemetry_;\n')
    return replace_once(source, snapshot, snapshot +
        '  keyboard_review_test::diagnosticsTimingGuiFrame = ImGui::GetFrameCount();\n'
        '  keyboard_review_test::diagnosticsTiming = {{"shown", telemetry.latest.frameIndex},\n'
        '      {"live", rendererTelemetry_.latest.frameIndex}, {"valid", telemetry.latest.valid},\n'
        '      {"paused", rendererDiagnosticsPausedTiming_.has_value()}};\n')


def selection_set_probe_headers(work):
    observation = work / 'keyboard_selection_sets_observation.h'
    observation.write_text('''#pragma once
#include <nlohmann/json.hpp>
namespace keyboard_selection_sets_test {
inline nlohmann::json snapshot;
inline int frame{-1};
inline int propertyFrame{-1};
}
''', encoding='utf-8')
    playback = replace_once(PROBE_HEADER.read_text(encoding='utf-8'),
                            '#include "windows_keyboard_review_observation.h"',
                            f'#include "{OBSERVATION_HEADER.as_posix()}"\n#include "{observation.as_posix()}"')
    playback = replace_once(playback, '      result["frame"] = context->FrameCount;',
                            '      if (keyboard_selection_sets_test::frame == context->FrameCount)\n'
                            '        result["bimSelectionSets"] = keyboard_selection_sets_test::snapshot;\n'
                            '      result["selectionSetPropertyVisible"] = keyboard_selection_sets_test::propertyFrame == context->FrameCount;\n'
                            '      result["frame"] = context->FrameCount;')
    header = work / 'keyboard_selection_sets_playback.h'
    header.write_text(playback, encoding='utf-8')
    return header, observation


def observe_selection_set_widgets(source):
    widgets = {
        'ImGui::TreeNode("Selection Sets")': '"Selection Sets"',
        'ImGui::InputText("Selection set name", &bimSelectionSetNameInput_)': '"Selection set name"',
        'ImGui::SmallButton("Create set from selection")': '"Create set from selection"',
        'ImGui::BeginCombo("Active selection set", preview.c_str())': '"Active selection set"',
        'ImGui::SmallButton("Delete set")': '"Delete set"',
        'ImGui::SmallButton("Restore")': '"Restore selection member"',
    }
    for expression, label in widgets.items():
        source = replace_once(source, expression, f'keyboard_review_test::ObserveWidget({label}, {expression})')
    option = 'ImGui::Selectable(bimSelectionSets_[i].label.c_str(),\n                                    selected)'
    source = replace_once(source, option, 'keyboard_review_test::ObserveNativeWidget('
        f'"Selection set option: " + bimSelectionSets_[i].label, {option})')
    source = replace_once(source, '  ImGui::NewFrame();\n',
                          '  keyboard_review_test::ApplyReplayMousePosition();\n  ImGui::NewFrame();\n')
    footer = '        ImGui::TextDisabled("Selection sets are stored in UI memory; "\n'
    return replace_once(source, footer, r'''        nlohmann::json probeSets = nlohmann::json::array();
        for (const auto& entry : bimSelectionSets_) {
          nlohmann::json members = nlohmann::json::array();
          for (const auto& member : entry.members)
            members.push_back({{"label", member.label}, {"guid", member.snapshot.selectedBimGuid},
                               {"sourceId", member.snapshot.selectedBimSourceId}});
          probeSets.push_back({{"id", entry.id}, {"label", entry.label}, {"members", std::move(members)}});
        }
        keyboard_selection_sets_test::frame = ImGui::GetFrameCount();
        keyboard_selection_sets_test::snapshot = {
            {"sets", std::move(probeSets)}, {"selected", selectedBimSelectionSetIndex_},
            {"inspectedGuid", bimInspection.hasSelection ? bimInspection.guid : std::string{}},
            {"status", statusMessage_}};
''' + footer)


def build_probe(build, work, smoke_only, diagnostics_workflow=False, diagnostics_extension=None,
                diagnostics_logs_extension=None, additional_ui_probes=()):
    cache = (build / 'CMakeCache.txt').read_text(encoding='utf-8')
    if 'CMAKE_BUILD_TYPE:STRING=Release' not in cache:
        raise RuntimeError('This workflow requires a Ninja Release build')
    ninja = re.search(r'^CMAKE_MAKE_PROGRAM:FILEPATH=(.+)$', cache, re.M)[1]
    playback_header, selection_observation = (PROBE_HEADER, None)
    if not smoke_only and not diagnostics_workflow:
        playback_header, selection_observation = selection_set_probe_headers(work)
    src = REPO / 'src/app/Application.cpp'
    code = src.read_text(encoding='utf-8')
    code = replace_once(code, '#include <dwmapi.h>',
                        '#include <dwmapi.h>\n#include "' + playback_header.as_posix() + '"')
    code = replace_once(code, '  uint64_t captureTick = 0;\n  while (!window_->shouldClose()) {',
                        '  uint64_t captureTick = 0;\n  keyboard_review_test::Playback playback;\n'
                        '  while (!window_->shouldClose()) {')
    code = replace_once(code, '    window_->pollEvents();\n    renderer_->processInput(dt);',
                        '    window_->pollEvents();\n'
                        '    playback.beforeFrame(window_->getNativeWindow(), *renderer_);\n'
                        '    renderer_->processInput(dt);')
    code = replace_once(code, '    renderer_->drawFrame(framebufferResized_);\n'
                        '    if (renderer_->gfxCaptureComplete()) break;',
                        '    renderer_->drawFrame(framebufferResized_);\n'
                        '    playback.afterFrame(window_->getNativeWindow(), *renderer_);\n'
                        '    if (renderer_->gfxCaptureComplete()) break;')
    target = 'src/CMakeFiles/VulkanSceneRenderer_Core.dir/app/Application.cpp.obj'
    objects = [compile_copy(ninja, build, work, src, code, target)]
    if diagnostics_workflow or not smoke_only:
        gui_src = REPO / 'src/utility/GuiManager.cpp'
        source = gui_src.read_text(encoding='utf-8')
        source = replace_once(source, '#include <imgui_stdlib.h>',
                              '#include <imgui_stdlib.h>\n#include "' + OBSERVATION_HEADER.as_posix() + '"')
    if diagnostics_workflow:
        target = 'src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/GuiManager.cpp.obj'
        source = observe_diagnostics_widgets(source)
        if diagnostics_extension:
            source = diagnostics_extension(source)
        objects.append(compile_copy(ninja, build, work, gui_src, source, target))
        if diagnostics_logs_extension:
            logs_src = REPO / 'src/utility/GuiManagerRendererDiagnosticsLogs.cpp'
            code = replace_once(logs_src.read_text(encoding='utf-8'), '#include <imgui_stdlib.h>',
                                '#include <imgui_stdlib.h>\n#include "' + OBSERVATION_HEADER.as_posix() + '"')
            target = 'src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/GuiManagerRendererDiagnosticsLogs.cpp.obj'
            objects.append(compile_copy(ninja, build, work, logs_src, diagnostics_logs_extension(code), target))
    elif not smoke_only:
        source = f'#include "{selection_observation.as_posix()}"\n' + observe_selection_set_widgets(source)
        property_row = ('                  ImGui::TextWrapped("%s", property.value.c_str());\n'
                        '                  ImGui::TableNextColumn();\n'
                        '                  ImGui::TextWrapped("%s", property.category.c_str());')
        source = replace_once(source, property_row, property_row.replace(
            '                  ImGui::TableNextColumn();',
            '                  keyboard_review_test::ObserveProperty(bimInspection.guid, bimPropertySearch_,\n'
            '                      property.name, property.value);\n'
            '                  if (property.name == "ReviewCheckRating" && bimPropertySearch_ == "ReviewCheckRating" && ImGui::IsItemVisible())\n'
            '                    keyboard_selection_sets_test::propertyFrame = ImGui::GetFrameCount();\n'
            '                  ImGui::TableNextColumn();'))
        expected_widgets = {
            'ImGui::SmallButton("Add point")': 'Add point',
            'ImGui::SmallButton("Undo annotation")': 'Undo annotation',
            'ImGui::SmallButton(editableOutline ? "Edit saved outline" : "Edit saved measurement")': 'Edit saved measurement',
            'ImGui::TreeNode("Export annotations")': 'Export annotations',
            'ImGui::InputText("##MeasurementCsvPath", &measurementCsvPath_)': 'Measurement CSV file',
            'ImGui::SmallButton("Export measurement CSV")': 'Export measurement CSV',
            'ImGui::SmallButton("Import BCF")': 'Import BCF',
            'ImGui::Button("Restore viewpoint")': 'Restore viewpoint',
            'ImGui::SmallButton("Export current BCF")': 'Export current BCF',
            'ImGui::Selectable((label + "###SavedMeasurement").c_str(), selectedMeasurement_ == index)': 'Saved measurement',
        }
        for expression, label in expected_widgets.items():
            source = replace_once(source, expression, f'keyboard_review_test::ObserveWidget("{label}", {expression})')
        measurements = source.index('void GuiManager::drawMeasurementsWindow(')
        finish = 'ImGui::Button("Finish")'
        source = source[:measurements] + replace_once(source[measurements:], finish,
            f'keyboard_review_test::ObserveWidget("Finish", {finish})')
        numeric_start = 'const bool valid = FiniteMeasurementPosition(measurementNumericEdit_);'
        numeric_tail = source.index(numeric_start)
        source = source[:numeric_tail] + source[numeric_tail:].replace('ImGui::SmallButton("Use coordinates")',
            'keyboard_review_test::ObserveWidget("Use coordinates", ImGui::SmallButton("Use coordinates"))', 1)
        saved_row = '    ShowItemTooltip(label, ImGuiHoveredFlags_ForTooltip);\n    ImGui::PopID();\n  }\n  ImGui::EndDisabled();'
        source = replace_once(source, saved_row,
            '    keyboard_review_test::ObserveMeasurement(record.canonicalValue, label);\n' + saved_row)
        target = 'src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/GuiManager.cpp.obj'
        objects.append(compile_copy(ninja, build, work, gui_src, source, target))

    for filename, instrument in additional_ui_probes:
        ui_source = REPO / 'src/utility' / filename
        code = ui_source.read_text(encoding='utf-8')
        code = replace_once(code, '#include <imgui_stdlib.h>',
                            '#include <imgui_stdlib.h>\n#include "' + OBSERVATION_HEADER.as_posix() + '"')
        target = f'src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/{filename}.obj'
        objects.append(compile_copy(ninja, build, work, ui_source, instrument(code), target))

    rule = 'CXX_EXECUTABLE_LINKER__VulkanSceneRenderer_Release'
    db = json.loads(subprocess.check_output([ninja, '-t', 'compdb', '-x', rule], cwd=build, text=True))
    command = next(row['command'] for row in db if row['output'] == 'VulkanSceneRenderer.exe')
    linker, flags = split_windows_tool(command.split(' -- ', 1)[1])
    flags = flags.split(' && ', 1)[0]
    exe = build / f'VulkanSceneRenderer-{work.name}.exe'
    destinations = {'out': exe, 'pdb': work / 'keyboard-review.pdb', 'implib': work / 'keyboard-review.lib'}
    for switch, path in destinations.items():
        flags, count = re.subn(rf'/{switch}:(?:"[^"]*"|\S+)', lambda _: f'/{switch}:"{path}"', flags, flags=re.I)
        if count != 1:
            raise RuntimeError(f'Unexpected /{switch} setting in Release link command')
    link_rsp = work / 'link.rsp'
    inputs = ' '.join(f'"{obj}"' for obj in objects)
    link_rsp.write_text(f'{inputs} {flags} /MANIFEST:EMBED\n', encoding='utf-8')
    subprocess.run([linker, '@' + str(link_rsp)], check=True, cwd=build)
    return exe


class Editor:
    def __init__(self, exe, work, extra_args=()):
        self.work = work
        self.sequence = 0
        self.log = work / 'editor.log'
        (work / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
        environment = {**os.environ, 'VK_LAYER_SETTINGS_PATH': str(work),
                       'VK_LOADER_DEBUG': 'layer', 'VK_LOADER_LAYERS_DISABLE': '~implicit~'}
        args = [str(exe), '--hidden', '--validation', '--width', '1280', '--height', '900',
                '--msaa', '1', '--no-taa', '--no-ddgi', '--no-ray-query', '--no-native-ray-cache',
                '--render-technique', 'deferred-raster', '--sky', 'plain',
                '--asset-cache-dir', str(work / 'cache'), *extra_args]
        with self.log.open('wb') as log:
            self.process = subprocess.Popen(args, cwd=work, env=environment, stdout=log, stderr=subprocess.STDOUT)

    def wait(self, action, condition, timeout=90):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if result := condition():
                return result
            if self.process.poll() is not None:
                raise RuntimeError(f'Editor exited while waiting for {action}. See {self.log}')
            time.sleep(0.07)
        raise TimeoutError(f'Waiting for {action}. See {self.log}')

    def command(self, action, **payload):
        self.sequence += 1
        request = self.work / f'keyboard-request-{self.sequence}.json'
        temporary = request.with_suffix('.tmp')
        temporary.write_text(json.dumps({'action': action, **payload}), encoding='utf-8')
        temporary.replace(request)
        response = self.work / f'keyboard-result-{self.sequence}.json'

        def read():
            try:
                data = response.read_bytes()
                return json.loads(data) if data.endswith(b'\n') else None
            except (OSError, json.JSONDecodeError):
                return None

        state = self.wait(action, read)
        assert state['action'] == action, state
        assert state['nativeDpi'] == 144 and state['styleScale'] == 1.5, state
        return state

    def keys(self, *names):
        return self.command('keys', keys=[VK[name] if name in VK else ord(name) for name in names])

    def text(self, text):
        return self.command('text', text=str(text))

    def observe(self, action, accept, timeout=12):
        return self.wait(action, lambda: accept(self.command('wait', frames=3)), timeout)

    def text_focus(self):
        return self.observe('an active text field', lambda state: state if state['wantTextInput'] else None)

    def widget_focus(self, label):
        state = self.observe(label, lambda state: state if state.get('focusedWidget') == label else None)
        assert state['focusVisible'] and state['navId'], state
        return state

    def tab_to(self, label, reverse=False):
        state = self.command('wait', frames=2)
        for _ in range(28):
            if state.get('focusedWidget') == label:
                assert state['focusVisible'] and state['navId'], state
                return state
            state = self.keys('Shift', 'Tab') if reverse else self.keys('Tab')
        raise AssertionError(f'Keyboard focus never reached {label!r}; last observation {state}')

    def capture(self, name):
        path = self.work / name
        self.command('screenshot', path=str(path))
        self.wait(name, lambda: path.exists() and path.stat().st_size > 0)
        return path

    def close(self):
        self.command('close')
        assert self.process.wait(60) == 0, self.log
        report = self.log.read_bytes().decode('utf-8', errors='replace')
        assert 'Inserted device layer "VK_LAYER_KHRONOS_validation"' in report, self.log
        assert not re.search(r'VUID-|SYNC-HAZARD|Validation Error|\bhazard detected\b', report, re.I), self.log


def make_review_fixture(work):
    original = REPO / 'tests/fixtures/measurement/ruler-millimetres.ifc'
    model = work / 'review-échelle.ifc'
    additions = """#200=IFCPROPERTYSINGLEVALUE('ReviewCheckRating',$,IFCLABEL('120 min'),$);
#201=IFCPROPERTYSET('0BBBBBBBBBBBBBBBBBBBBB',$,'Pset_KeyboardReview',$,(#200));
#202=IFCRELDEFINESBYPROPERTIES('1BBBBBBBBBBBBBBBBBBBBB',$,$,$,(#45),#201);
"""
    doc = original.read_text(encoding='utf-8')
    model.write_text(replace_once(doc, 'ENDSEC;\nEND-ISO-10303-21;', additions + 'ENDSEC;\nEND-ISO-10303-21;'),
                     encoding='utf-8')
    viewpoint = work / 'coupe-entrée.bcfv'
    viewpoint.write_text(f'''<?xml version="1.0" encoding="UTF-8"?>
<VisualizationInfo Guid="2eef5bf7-652e-48c9-8f78-ee8cefbeb73e">
  <Components><Selection><Component IfcGuid="{IFC_GUID}"/></Selection></Components>
  <PerspectiveCamera>
    <CameraViewPoint><X>4</X><Y>7</Y><Z>3</Z></CameraViewPoint>
    <CameraDirection><X>0</X><Y>-1</Y><Z>0</Z></CameraDirection>
    <CameraUpVector><X>0</X><Y>0</Y><Z>1</Z></CameraUpVector>
    <FieldOfView>60</FieldOfView><AspectRatio>1.422222222</AspectRatio>
  </PerspectiveCamera>
  <ClippingPlanes><ClippingPlane>
    <Location><X>0</X><Y>0</Y><Z>0.25</Z></Location>
    <Direction><X>0</X><Y>0</Y><Z>1</Z></Direction>
  </ClippingPlane></ClippingPlanes>
</VisualizationInfo>
''', encoding='utf-8')
    return model, viewpoint


def expect_number(observed, value):
    assert math.isclose(float(observed), value, rel_tol=0.0, abs_tol=1e-6), (observed, value)


def select_coordinates(editor, x, action):
    editor.text_focus()
    editor.keys('Ctrl', 'A')
    editor.text(x)
    for _ in range(3):
        editor.keys('Tab')
    editor.widget_focus(action)
    editor.keys('Enter')


def export_current_bcf(editor, path):
    editor.keys('Ctrl', 'Shift', 'V')
    editor.text_focus()
    editor.keys('Ctrl', 'A')
    editor.text(path)
    editor.keys('Enter')
    editor.widget_focus('Import BCF')
    editor.keys('Tab')
    editor.widget_focus('Export current BCF')
    editor.keys('Enter')
    editor.wait('exported section viewpoint', path.is_file)
    return ElementTree.parse(path)


def selection_set_deletion(editor, work):
    def receipt(labels, selected):
        def matches(state):
            page = state.get('bimSelectionSets', {})
            return page if ([row['label'] for row in page.get('sets', [])] == labels and
                            page.get('selected') == selected) else None
        return editor.observe('selection sets and active member', matches)

    def focus_sets():
        editor.keys('Ctrl', 'Shift', 'P')
        state = editor.command('wait', frames=3)
        if state['wantTextInput']:
            editor.keys('Escape')
        editor.tab_to('Selection Sets', reverse=True)

    focus_sets()
    editor.keys('Enter')
    receipt([], -1)
    created = []
    for index, name in enumerate(('Set A', 'Set B', 'Set C')):
        editor.tab_to('Selection set name', reverse=index > 0)
        editor.text_focus()
        editor.keys('Ctrl', 'A')
        editor.text(name)
        editor.tab_to('Create set from selection')
        editor.keys('Enter')
        state = receipt(['Set A', 'Set B', 'Set C'][:index + 1], index)
        row = state['sets'][-1]
        assert len(row['members']) == 1 and row['members'][0]['guid'] == IFC_GUID, state
        created.append(row)
    assert len({row['id'] for row in created}) == 3, created
    editor.capture('selection-sets-populated.png')

    editor.tab_to('Active selection set')
    editor.keys('Enter')
    editor.widget_focus('Selection set option: Set C')
    option = editor.observe('visible Set B option', lambda state:
                            state.get('nativeWidgets', {}).get('Selection set option: Set B'))
    editor.command('click', position=[round(axis) for axis in option])
    receipt(['Set A', 'Set B', 'Set C'], 1)
    editor.tab_to('Delete set')
    editor.keys('Enter')
    middle = receipt(['Set A', 'Set C'], 1)
    assert middle['sets'] == [created[0], created[2]], middle
    editor.capture('selection-sets-successor.png')
    editor.widget_focus('Delete set')
    editor.keys('Enter')
    last = receipt(['Set A'], 0)
    assert last['sets'] == [created[0]], last
    editor.capture('selection-sets-predecessor.png')

    # Restore a surviving member after changing the real inspected IFC element.
    editor.keys('Ctrl', 'F')
    editor.text_focus()
    editor.keys('Ctrl', 'A')
    editor.text(OTHER_IFC_GUID)
    editor.keys('Enter')
    editor.observe('the other IFC selection', lambda state: state if
        state.get('bimSelectionSets', {}).get('inspectedGuid') == OTHER_IFC_GUID else None)
    focus_sets()
    editor.tab_to('Restore selection member')
    editor.keys('Enter')
    restored = editor.observe('surviving selection member restored', lambda state:
        state.get('bimSelectionSets') if state.get('bimSelectionSets', {}).get('inspectedGuid') == IFC_GUID and
        state.get('bimSelectionSets', {}).get('status') == 'Restored BIM selection set member' else None)
    assert restored['sets'] == [created[0]] and restored['selected'] == 0, restored
    editor.tab_to('Delete set', reverse=True)
    editor.keys('Enter')
    empty = receipt([], -1)
    editor.capture('selection-sets-empty.png')

    # A normal inspector shortcut must remain usable after the final deletion.
    editor.keys('Ctrl', 'Shift', 'P')
    editor.text_focus()
    editor.keys('Ctrl', 'A')
    editor.text(PROPERTY_NAME)
    property_state = editor.observe('property inspector after deleting all sets', lambda state:
        state if state.get('selectionSetPropertyVisible') and state.get('property', {}).get('guid') == IFC_GUID and
        state.get('property', {}).get('name') == PROPERTY_NAME else None)
    assert property_state['property']['value'] == '120 min', property_state
    result = {'created': created, 'afterMiddleDelete': middle, 'afterLastDelete': last,
              'restored': restored, 'empty': empty, 'propertyAfterDelete': property_state['property']}
    (work / 'selection-set-deletion.json').write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')
    print('Selection sets deleted through native controls; successor, predecessor, surviving Restore and empty state verified.',
          flush=True)
    return result


def keyboard_review(editor, work, expected_revision=None):
    model, viewpoint = make_review_fixture(work)
    original_hash = hashlib.sha256(model.read_bytes()).hexdigest()
    ready = editor.command('wait', frames=3)
    assert ready['keyboardNavigation'], ready

    editor.keys('Ctrl', 'O')
    opened = editor.text_focus()
    assert opened['navWindow'] == 'Open model' and opened['activeId'], opened
    editor.text(model)
    editor.keys('Enter')
    telemetry = work / 'open-model.json'

    def model_loaded():
        editor.command('telemetry', path=str(telemetry))
        evidence = json.loads(telemetry.read_bytes())
        return evidence if Path(evidence['scene']['auxiliary']).resolve() == model.resolve() else None

    loaded = editor.wait('loaded millimetre-authored IFC', model_loaded)
    assert loaded['build']['configuration'] == 'Release', loaded['build']
    if expected_revision:
        revision = loaded['build']['revision']
        assert revision.startswith(expected_revision) and not revision.endswith('-dirty'), loaded['build']
    print('Keyboard Open loaded the IFC fixture.', flush=True)
    editor.keys('Ctrl', 'F')
    editor.text_focus()
    editor.text(IFC_GUID)
    editor.keys('Enter')
    editor.keys('Ctrl', 'Shift', 'P')
    editor.text_focus()
    editor.text(PROPERTY_NAME)
    property_state = editor.command('wait', frames=4)
    if 'property' not in property_state:
        editor.keys('Tab')
        editor.keys('PageDown')
        property_state = editor.observe('the visible IFC property', lambda state: state if 'property' in state else None)
    expected_property = {'guid': IFC_GUID, 'filter': PROPERTY_NAME, 'name': PROPERTY_NAME, 'value': '120 min'}
    assert property_state['property'] == expected_property, property_state
    editor.capture('inspected-property.png')
    if property_state['wantTextInput']:
        editor.keys('Escape')
    print('GUID lookup and expanded property readout verified.', flush=True)

    editor.keys('Ctrl', 'Shift', 'M')
    numeric_focus = editor.text_focus()
    assert numeric_focus['activeId'], numeric_focus
    suppressed = editor.keys('Ctrl', 'Shift', 'V')
    assert suppressed['activeId'] == numeric_focus['activeId'] and suppressed['wantTextInput'], suppressed
    assert suppressed['navWindow'] == numeric_focus['navWindow'], suppressed
    select_coordinates(editor, '0', 'Add point')
    select_coordinates(editor, '2', 'Add point')
    editor.widget_focus('Finish')
    editor.keys('Enter')
    created = editor.widget_focus('Saved measurement')
    expect_number(created['measurement']['canonicalValue'], 2.0)
    editor.tab_to('Edit saved measurement')
    editor.keys('Enter')
    select_coordinates(editor, '3', 'Use coordinates')
    editor.widget_focus('Finish')
    editor.keys('Enter')
    corrected = editor.widget_focus('Saved measurement')
    expect_number(corrected['measurement']['canonicalValue'], 3.0)
    editor.tab_to('Undo annotation', reverse=True)
    editor.keys('Enter')
    undone = editor.observe('the prior saved ruler after undo', lambda state:
        state if math.isclose(state.get('measurement', {}).get('canonicalValue', math.nan), 2.0,
                             rel_tol=0.0, abs_tol=1e-6) else None)
    editor.tab_to('Export annotations')
    editor.keys('Enter')
    editor.tab_to('Measurement CSV file')
    editor.text_focus()
    csv_path = work / 'mesures-échelle.csv'
    editor.text(csv_path)
    editor.tab_to('Export measurement CSV')
    editor.keys('Enter')
    editor.wait('measurement CSV evidence', csv_path.is_file)
    with csv_path.open(newline='', encoding='utf-8') as stream:
        row, = csv.DictReader(stream)
    assert row['canonical_unit'] == row['display_unit'] == 'm', row
    assert row['calibration'] == 'known', row
    expect_number(row['canonical_value'], 2.0)
    expect_number(row['display_value'], 2.0)
    expect_number(row['meters_per_renderer_unit'], 1.0)
    anchors = json.loads(row['anchors_json'])
    assert all(not anchor['fromGeometry'] and anchor['source'] is None for anchor in anchors), row
    positions = [a['worldPosition'] for a in anchors]
    assert positions == [[0.0, 0.0, 0.0], [2.0, 0.0, 0.0]], row
    print('Ruler created at 2 m, corrected to 3 m, undone, and exported at 2 m.', flush=True)

    editor.keys('Ctrl', 'F')
    editor.text_focus()
    editor.keys('Ctrl', 'A')
    editor.text(OTHER_IFC_GUID)
    editor.keys('Enter')
    prior_view = export_current_bcf(editor, work / 'before-restore.bcfv')
    prior_component = prior_view.find('./Components/Selection/Component')
    assert prior_component is not None and prior_component.get('IfcGuid') == OTHER_IFC_GUID
    assert not prior_view.findall('./ClippingPlanes/ClippingPlane')

    editor.keys('Ctrl', 'Shift', 'V')
    editor.text_focus()
    editor.keys('Ctrl', 'A')
    editor.text(viewpoint)
    editor.keys('Enter')
    editor.widget_focus('Import BCF')
    editor.keys('Enter')
    editor.widget_focus('Restore viewpoint')
    editor.keys('Enter')
    bcf_path = work / 'coupe-rétablie.bcfv'
    document = export_current_bcf(editor, bcf_path)
    component = document.find('./Components/Selection/Component')
    assert component is not None and component.get('IfcGuid') == IFC_GUID, bcf_path
    clipping_plane, = document.findall('./ClippingPlanes/ClippingPlane')
    for axis, location, normal in [('X', 0.0, 0.0), ('Y', 0.0, 0.0), ('Z', 0.25, 1.0)]:
        expect_number(clipping_plane.findtext(f'Location/{axis}'), location)
        expect_number(clipping_plane.findtext(f'Direction/{axis}'), normal)
    assert hashlib.sha256(model.read_bytes()).hexdigest() == original_hash, model
    editor.capture('section-review.png')
    selection_sets = selection_set_deletion(editor, work)
    (work / 'proof-summary.json').write_text(json.dumps({
        'windows': platform.version(), 'nativeDpi': ready['nativeDpi'], 'editorScale': ready['styleScale'],
        'rendererBuild': loaded['build'],
        'property': property_state['property'], 'priorIfcGuid': OTHER_IFC_GUID, 'restoredIfcGuid': IFC_GUID,
        'shortcutSuppressedInActiveNumericField': True,
        'rulerCreatedMeters': created['measurement']['canonicalValue'],
        'rulerCorrectedMeters': corrected['measurement']['canonicalValue'],
        'rulerAfterUndoMeters': undone['measurement']['canonicalValue'],
        'csv': csv_path.name, 'csvStatus': row['status'], 'viewpoint': bcf_path.name,
        'sectionLocationBCF': [0.0, 0.0, 0.25], 'sectionNormalBCF': [0.0, 0.0, 1.0],
        'selectionSetDeletion': selection_sets,
        'modelSha256': original_hash,
    }, indent=2) + '\n', encoding='utf-8')
    print('Restored and exported the sectioned viewpoint with the selected IFC GUID.', flush=True)


def diagnostics_workflow(editor):
    def size(width, height):
        state = editor.command('diagnostics-size', size=[width, height])
        min_width, min_height = state['diagnosticsMinSize']
        assert width >= min_width and height >= min_height, state
        editor.observe('requested floating diagnostics window size', lambda state:
            not state['diagnosticsDocked'] and state['diagnosticsSize'] == [width, height])

    def choose(label):
        editor.tab_to(label)
        editor.keys('Enter')

    def timing(expect_paused):
        def matching(state):
            sample = state.get('diagnosticsTiming', {})
            return sample if sample.get('valid') and sample['paused'] == expect_paused else None
        return editor.observe('valid paused timing' if expect_paused else 'valid live timing', matching)

    editor.keys('Ctrl', 'Shift', 'D')
    editor.observe('Renderer Diagnostics after native shortcut', lambda state: state.get('diagnosticsVisible'))
    size(980, 620)
    choose('Timing')
    before = timing(False)
    choose('Pause timing')
    paused = timing(True)
    assert paused['shown'] >= before['shown'], (before, paused)
    later = editor.command('wait', frames=12)['diagnosticsTiming']
    assert later['paused'] and later['shown'] == paused['shown'] and later['live'] > paused['live'], later

    size(320, 420)
    assert timing(True)['shown'] == paused['shown']
    choose('Diagnostics section')
    choose('Passes')
    editor.observe('leaving Timing in the compact selector', lambda state: 'diagnosticsTiming' not in state)
    choose('Diagnostics section')
    choose('Timing')
    assert timing(True)['shown'] == paused['shown']
    editor.capture('diagnostics-timing-paused.png')
    choose('Resume live')
    resumed = timing(False)
    assert resumed['shown'] > paused['shown'] and resumed['shown'] == resumed['live'], resumed

    size(235, 125)
    choose('Actions')
    choose('Copy frame report')
    report = editor.observe('copied frame report', lambda state: state.get('diagnosticsClipboard'))
    assert all(field in report for field in ('Renderer Diagnostics', 'Window client', 'Framebuffer')), report
    (editor.work / 'diagnostics-frame-report.txt').write_text(report, encoding='utf-8')
    print('Verified wide and compact Diagnostics navigation, held timing and resume, and report copy through Actions.', flush=True)


def main():
    arguments = argparse.ArgumentParser(description=__doc__)
    arguments.add_argument('--build-dir', required=True, type=Path)
    arguments.add_argument('--output-dir', required=True, type=Path)
    workflows = arguments.add_mutually_exclusive_group()
    workflows.add_argument('--smoke-only', action='store_true', help='Verify native playback without running the review')
    workflows.add_argument('--diagnostics-workflow', action='store_true', help='Exercise responsive diagnostics and timing playback')
    arguments.add_argument('--probe-exe', type=Path, help='Reuse a matching private test executable')
    arguments.add_argument('--expected-revision', help='Require a clean renderer build at this commit or prefix')
    args = arguments.parse_args()
    if os.name != 'nt':
        raise RuntimeError('Windows is required for this keyboard review check')
    build = args.build_dir.resolve(strict=True)
    root = args.output_dir.resolve()
    when = datetime.now(timezone.utc).strftime('%Y%m%d-%H%M%S-%f')
    work = root / f'keyboard-review-{when}'
    work.mkdir(parents=True)
    print(f'Windows {platform.version()}\nEvidence {work}', flush=True)
    exe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(
        build, work, args.smoke_only, args.diagnostics_workflow)
    print(f'Playback executable {exe}', flush=True)
    editor = Editor(exe, work)
    try:
        if args.smoke_only or args.diagnostics_workflow:
            ready = editor.command('wait', frames=3)
            if args.expected_revision:
                telemetry = work / 'startup-telemetry.json'
                editor.command('telemetry', path=str(telemetry))
                build_info = json.loads(telemetry.read_bytes())['build']
                revision = build_info['revision']
                assert revision.startswith(args.expected_revision) and not revision.endswith('-dirty'), build_info
            print(f'Windows window DPI {ready["nativeDpi"]}, editor scale {ready["styleScale"]}', flush=True)
            if args.diagnostics_workflow:
                diagnostics_workflow(editor)
            else:
                for attempt in ('open', 'refocus'):
                    editor.keys('Ctrl', 'Shift', 'D')
                    editor.observe(f'Renderer Diagnostics {attempt} after native shortcut',
                        lambda state: state if state.get('diagnosticsVisible') and
                            'Renderer Diagnostics' in state['navWindow'] else None)
                editor.capture('diagnostics.png')
        else:
            keyboard_review(editor, work, args.expected_revision)
        editor.close()
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)


if __name__ == '__main__':
    main()
