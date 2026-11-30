"""Replay the Windows renderer diagnostics workspace through native input.

Use the Visual Studio developer shell and Vulkan validation configuration of a
Ninja Release build. The probe links private copies of Application and
GuiManager against the build and records widget and window receipts. It uses
native Windows messages for clicks with test coordinates in the hidden window.
"""

import argparse
from datetime import datetime, timezone
import json
import os
from pathlib import Path

from keyboard_review_windows_runtime_regression import Editor, build_probe, replace_once


def observe_navigation_widgets(source):
    frame = '  ImGui::NewFrame();\n'
    source = replace_once(source, frame, '  keyboard_review_test::ApplyReplayMousePosition();\n' + frame)
    widgets = {
        'ImGui::BeginMenu("View")': '"View menu"',
        'ImGui::BeginCombo("##DiagnosticsSection", current->label)': '"Section picker"',
        'ImGui::Selectable(section.label, selected)': '"Section option: " + std::string(section.label)',
        'ImGui::Button("Report##DiagnosticReport")': '"Report"',
        'ImGui::MenuItem("Copy frame report")': '"Copy frame report"',
        'ImGui::MenuItem("Float Renderer Diagnostics")': '"Float Renderer Diagnostics"',
        'ImGui::MenuItem("Dock Renderer Diagnostics")': '"Dock Renderer Diagnostics"',
        'ImGui::MenuItem("Expand Renderer Diagnostics")': '"Expand Renderer Diagnostics"',
        'ImGui::MenuItem("Restore Renderer Diagnostics")': '"Restore Renderer Diagnostics"',
        'ImGui::InputTextWithHint("##PassSearch", "Search passes", &rendererDiagnosticsPassSearch_)': '"Pass search"',
        'ImGui::Button("Options##PassOptions")': '"Pass options"',
        'ImGui::MenuItem("Inspect selected pass", nullptr, false, selected != renderPassToggles_.end())':
            '"Inspect selected pass"',
        'ImGui::Selectable(pass.name.c_str(), isSelected, ImGuiSelectableFlags_SpanAllColumns)':
            '"Pass row: " + pass.name',
    }
    for expression, name in widgets.items():
        source = replace_once(source, expression, f'keyboard_review_test::ObserveNativeWidget({name}, {expression})')
    search = 'ImGui::InputTextWithHint("##PassSearch", "Search passes", &rendererDiagnosticsPassSearch_));\n'
    source = replace_once(source, search, search + '  keyboard_review_test::ObservePassSearch(rendererDiagnosticsPassSearch_);\n')
    detail = '    ImGui::TextWrapped("%s", selected->name.c_str());\n'
    return replace_once(source, detail, detail + '    keyboard_review_test::ObservePassDetails(*selected);\n')


def exercise(editor, expected_revision):
    def click(label):
        center = editor.observe(label, lambda state: state.get('nativeWidgets', {}).get(label))
        editor.command('click', position=[round(point) for point in center])

    def detail(name, popup):
        def matches(state):
            item = state.get('passDetails', {})
            return item if item.get('name') == name and item.get('popup') == popup and item['visible'] else None
        return editor.observe(f'{name} pass details', matches)

    def view_action(label):
        click('View menu')
        click(f'{label} Renderer Diagnostics')

    def geometry(state):
        return [*state['diagnosticsPosition'], *state['diagnosticsSize']]

    def same_bounds(a, b):
        return all(abs(x - y) <= 1 for x, y in zip(a, b, strict=True))

    def float_panel(controls):
        view_action('Float')

        def centered(state):
            area = state.get('editorWorkRect')
            if not area or not state.get('diagnosticsVisible') or state['diagnosticsDocked']:
                return None
            x, y = state['diagnosticsPosition']
            width, height = state['diagnosticsSize']
            vx, vy, vw, vh = area
            if width < vw * 0.65 or height < vh * 0.65:
                return None
            if abs(x + width / 2 - vx - vw / 2) > 8 or abs(y + height / 2 - vy - vh / 2) > 8:
                return None
            return state

        state = editor.observe('roomy centered floating diagnostics', centered)
        assert state['sceneControlsGeometry'] == controls, state
        return state

    def fills_editor(state):
        area = state.get('editorWorkRect')
        if area and state.get('diagnosticsVisible') and not state['diagnosticsDocked'] and same_bounds(geometry(state), area):
            return state

    def expand_panel(controls):
        view_action('Expand')
        state = editor.observe('expanded diagnostics fills the editor work area', fills_editor)
        assert state['sceneControlsGeometry'] == controls, state
        return state

    def resize_expanded(size):
        editor.command('window-size', size=size)
        return editor.observe(f'expanded diagnostics follows {size} Windows client area', lambda state:
            fills_editor(state) if state['nativeClientSize'] == size else None)

    def docked_panel(dock_id, controls):
        state = editor.observe('diagnostics returned to the original dock', lambda state:
            state if state.get('diagnosticsVisible') and state.get('diagnosticsDockId') == dock_id else None)
        assert state['sceneControlsGeometry'] == controls, state
        return state

    def check_filter(state, name):
        assert state.get('passSearch') == name and 'Pass search' in state['nativeWidgets'], state

    def check_selection(observed, selected):
        for key in ('name', 'id', 'requested', 'protected'):
            assert observed[key] == selected[key], observed

    if expected_revision:
        telemetry = editor.work / 'startup-telemetry.json'
        editor.command('telemetry', path=str(telemetry))
        build = json.loads(telemetry.read_bytes())['build']
        assert build['revision'].startswith(expected_revision) and not build['revision'].endswith('-dirty'), build

    editor.keys('Ctrl', 'Shift', 'D')
    first = editor.observe('Renderer Diagnostics with the editor dock', lambda state:
        state if state.get('diagnosticsVisible') and state.get('sceneControlsGeometry') else None)
    assert first['diagnosticsDocked'] and first['sceneControlsGeometry'][0] != 0, first
    controls = first['sceneControlsGeometry']
    dock_id = first['diagnosticsDockId']
    float_panel(controls)

    tiny_size = [235, 125]
    editor.command('diagnostics-size', size=tiny_size, position=[35, 130])
    tiny = editor.observe('report and section picker visible at minimum test size', lambda state:
        state if state.get('diagnosticsSize') == tiny_size and
        {'Section picker', 'Report'} <= state.get('nativeWidgets', {}).keys() else None)
    picker, report = (tiny['nativeWidgets'][label] for label in ('Section picker', 'Report'))
    assert picker[0] < report[0] and abs(picker[1] - report[1]) <= 1, tiny
    editor.capture('diagnostics-tiny-header.png')
    click('Report')
    editor.observe('tiny report menu opens', lambda state: 'Copy frame report' in state.get('nativeWidgets', {}))
    editor.keys('Escape')
    click('Section picker')
    click('Section option: Passes')

    compact_size = [360, 235]
    editor.command('diagnostics-size', size=compact_size, position=[35, 130])
    compact = editor.observe('compact pass rows', lambda state:
        state if state.get('diagnosticsSize') == compact_size and
            any(label.startswith('Pass row: ') for label in state.get('nativeWidgets', {})) else None)
    row = min((label for label in compact['nativeWidgets'] if label.startswith('Pass row: ')),
              key=lambda label: compact['nativeWidgets'][label][1])
    name = row.removeprefix('Pass row: ')
    click('Pass search')
    editor.text(name)
    editor.observe('search narrowed to the chosen pass', lambda state:
        state.get('passSearch') == name and row in state.get('nativeWidgets', {}))
    click(row)
    first_details = detail(name, True)
    editor.keys('Escape')
    click('Pass options')
    click('Inspect selected pass')
    assert detail(name, True) == first_details
    editor.capture('diagnostics-compact-pass.png')
    editor.keys('Escape')

    expanded = expand_panel(controls)
    check_filter(expanded, name)
    check_selection(detail(name, False), first_details)
    native_size = expanded['nativeClientSize']
    smaller = resize_expanded([native_size[0] - 180, native_size[1] - 120])
    assert smaller['editorWorkRect'][2] < expanded['editorWorkRect'][2], smaller
    assert smaller['editorWorkRect'][3] < expanded['editorWorkRect'][3], smaller
    check_filter(smaller, name)
    check_selection(detail(name, False), first_details)
    resized_back = resize_expanded(native_size)
    assert resized_back['editorWorkRect'] == expanded['editorWorkRect'], resized_back
    editor.capture('diagnostics-expanded-pass.png')
    view_action('Restore')
    restored = editor.observe('diagnostics restored to its previous floating bounds', lambda state:
        state if state.get('diagnosticsVisible') and not state['diagnosticsDocked'] and
        geometry(state) == geometry(compact) else None)
    assert restored['sceneControlsGeometry'] == controls, restored
    check_filter(restored, name)
    click('Pass options')
    click('Inspect selected pass')
    check_selection(detail(name, True), first_details)
    editor.keys('Escape')

    floating = float_panel(controls)
    check_filter(floating, name)
    check_selection(detail(name, False), first_details)
    editor.capture('diagnostics-floating-pass.png')

    view_action('Dock')
    docked = docked_panel(dock_id, controls)
    check_filter(docked, name)
    check_selection(detail(name, False), first_details)
    check_filter(expand_panel(controls), name)
    check_selection(detail(name, False), first_details)
    view_action('Restore')
    check_filter(docked_panel(dock_id, controls), name)
    check_selection(detail(name, False), first_details)
    editor.capture('diagnostics-redocked-pass.png')
    print(f'Windows Diagnostics preserved {name} and its filter through expand, restore, float and dock.', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', required=True, type=Path)
    parser.add_argument('--output-dir', required=True, type=Path)
    parser.add_argument('--probe-exe', type=Path)
    parser.add_argument('--expected-revision')
    args = parser.parse_args()
    if os.name != 'nt':
        raise RuntimeError('Windows is required for this diagnostics check')
    build = args.build_dir.resolve(strict=True)
    stamp = datetime.now(timezone.utc).strftime('%Y%m%d-%H%M%S-%f')
    work = args.output_dir.resolve() / f'diagnostics-navigation-{stamp}'
    work.mkdir(parents=True)
    print(f'Evidence {work}', flush=True)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(
        build, work, False, True, observe_navigation_widgets)
    editor = Editor(probe, work)
    try:
        exercise(editor, args.expected_revision)
        editor.close()
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)


if __name__ == '__main__':
    main()
