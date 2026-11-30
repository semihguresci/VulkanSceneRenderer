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
        'ImGui::MenuItem("Float Renderer Diagnostics")': '"Float Renderer Diagnostics"',
        'ImGui::InputTextWithHint("##PassSearch", "Search passes", &rendererDiagnosticsPassSearch_)': '"Pass search"',
        'ImGui::Button("Options##PassOptions")': '"Pass options"',
        'ImGui::MenuItem("Inspect selected pass", nullptr, false, selected != renderPassToggles_.end())':
            '"Inspect selected pass"',
        'ImGui::Selectable(pass.name.c_str(), isSelected, ImGuiSelectableFlags_SpanAllColumns)':
            '"Pass row: " + pass.name',
    }
    for expression, name in widgets.items():
        source = replace_once(source, expression, f'keyboard_review_test::ObserveNativeWidget({name}, {expression})')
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

    def float_panel(controls):
        click('View menu')
        click('Float Renderer Diagnostics')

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
    float_panel(controls)
    editor.tab_to('Passes')
    editor.keys('Enter')
    editor.observe('Passes list opened', lambda state: 'Pass search' in state.get('nativeWidgets', {}))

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
    click(row)
    first_details = detail(name, True)
    editor.keys('Escape')
    click('Pass options')
    click('Inspect selected pass')
    assert detail(name, True) == first_details
    editor.capture('diagnostics-compact-pass.png')
    editor.keys('Escape')

    float_panel(controls)
    expanded_details = detail(name, False)
    assert expanded_details['requested'] == first_details['requested'], expanded_details
    assert expanded_details['protected'] == first_details['protected'], expanded_details
    editor.capture('diagnostics-floating-pass.png')
    print(f'Windows Diagnostics preserved {name} across compact inspection and floating placement.', flush=True)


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
