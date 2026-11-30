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
import re

from keyboard_review_windows_runtime_regression import Editor, build_probe, replace_once


def observe_navigation_widgets(source):
    frame = '  ImGui::NewFrame();\n'
    source = replace_once(source, frame, '  keyboard_review_test::ApplyReplayMousePosition();\n' + frame)
    widgets = {
        'ImGui::BeginMenu("View")': '"View menu"',
        'ImGui::Button(section.label)': '"Section tab: " + std::string(section.label)',
        'ImGui::BeginCombo("##DiagnosticsSection", current->label)': '"Section picker"',
        'ImGui::Selectable(section.label, selected)': '"Section option: " + std::string(section.label)',
        'ImGui::Button("Actions##DiagnosticActions")': '"Actions"',
        'ImGui::MenuItem("Copy frame report")': '"Copy frame report"',
        'ImGui::MenuItem("Copy window details")': '"Copy window details action"',
        'ImGui::MenuItem("Save diagnostics report…")': '"Save diagnostics report"',
        'ImGui::MenuItem("Float panel")': '"Float panel"',
        'ImGui::MenuItem("Dock panel", nullptr, false, canDock)': '"Dock panel"',
        'ImGui::MenuItem(restore ? "Restore panel" : "Expand panel")': 'restore ? "Restore panel" : "Expand panel"',
        'ImGui::SmallButton("Window details")': '"Window details"',
        'ImGui::SmallButton("Inspect viewport")': '"Inspect viewport"',
        'ImGui::SmallButton("Inspect timing")': '"Inspect timing"',
        'ImGui::SmallButton(reset)': 'ray ? "Return to Beauty" : "Return to Lit"',
        'ImGui::BeginCombo(label, rasterDisplayLabel())': 'label',
        'ImGui::Selectable(name, active)': '"Raster display: " + std::string(name)',
        'ImGui::Button("Copy window details")': '"Copy window details"',
        'ImGui::CollapsingHeader("Monitor details")': '"Monitor details"',
        'ImGui::CollapsingHeader("Vulkan presentation")': '"Vulkan presentation"',
        'ImGui::CollapsingHeader("Device and session")': '"Device and session"',
        'ImGui::CollapsingHeader(historyHeading.c_str())': '"Presentation changes"',
        'ImGui::SmallButton("View changes")': '"View changes"',
        'ImGui::SmallButton("Back to summary")': '"Back to summary"',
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
    overview = '    ImGui::TextWrapped("Viewport display  %.*s", static_cast<int>(viewName.size()), viewName.data());\n'
    source = replace_once(source, overview, overview +
        '    if (ImGui::IsItemVisible()) keyboard_review_test::ObserveDiagnosticsOverview(rendererName, viewName);\n')
    section = '    const auto section = std::ranges::find(sections, rendererDiagnosticsTab_, &Section::id);\n'
    source = replace_once(source, section, section + '    keyboard_review_test::ObserveDiagnosticsSection(section->label);\n')
    window = ('void GuiManager::drawRendererDiagnosticsWindow() {\n'
              '  const auto window = ReadDiagnosticWindowContext(rendererTelemetry_.latest);\n')
    source = replace_once(source, window, window +
        '  keyboard_review_test::ObserveDiagnosticsWindow(window, rendererPresentationChangesReport());\n')
    metric = ('      ImGui::TextWrapped("%s", value.c_str());\n'
              '    };\n'
              '    metric("Window client", window.client);')
    source = replace_once(source, metric, metric.replace('    };\n',
        '      keyboard_review_test::ObserveDiagnosticsWindowMetric(label, value);\n    };\n'))
    latest_change = 'ImGui::TextWrapped("%s", caption.c_str());'
    source = replace_once(source, latest_change, latest_change +
        '\n    keyboard_review_test::ObserveDiagnosticsLatestChange(caption);')
    history_row = 'detail(change.title.c_str(), description.c_str());'
    source = replace_once(source, history_row, history_row +
        '\n        keyboard_review_test::ObserveDiagnosticsHistoryRow(change.title, description);')
    search = 'ImGui::InputTextWithHint("##PassSearch", "Search passes", &rendererDiagnosticsPassSearch_));\n'
    source = replace_once(source, search, search + '  keyboard_review_test::ObservePassSearch(rendererDiagnosticsPassSearch_);\n')
    detail = '    ImGui::TextWrapped("%s", selected->name.c_str());\n'
    return replace_once(source, detail, detail + '    keyboard_review_test::ObservePassDetails(*selected);\n')


def observe_log_widgets(source):
    controls = {
        ('ImGui::InputTextWithHint(\n'
         '      "##LogSearch", shallow ? "Search logs" : "Search source or message", &rendererDiagnosticsLogSearch_)'):
            '"Log search"',
        ('ImGui::Selectable(SeverityLabel(entry.severity), selected,\n'
         '                              ImGuiSelectableFlags_SpanAllColumns)'):
            '"Log row: " + std::to_string(entry.sequence)',
        'ImGui::SmallButton("Copy message")': '"Copy message"',
    }
    for expression, name in controls.items():
        source = replace_once(source, expression, f'keyboard_review_test::ObserveNativeWidget({name}, {expression})')
    layout = '  const bool inlineDetails = sideBySide || stacked;\n'
    source = replace_once(source, layout, layout +
        '  keyboard_review_test::ObserveDiagnosticsLogs(rendererDiagnosticsLogSearch_, matches.size(), sideBySide);\n')
    detail = '    const auto &entry = *pinned;\n'
    return replace_once(source, detail, detail +
        '    keyboard_review_test::ObserveDiagnosticsLogDetails(entry.sequence, entry.message, '
        'selected->last - selected->first + 1);\n')


def exercise(editor, expected_revision):
    def click(label):
        center = editor.observe(label, lambda state: state.get('nativeWidgets', {}).get(label))
        return editor.command('click', position=[round(point) for point in center])

    def detail(name, popup):
        def matches(state):
            item = state.get('passDetails', {})
            return item if item.get('name') == name and item.get('popup') == popup and item['visible'] else None
        return editor.observe(f'{name} pass details', matches)

    def view_action(label):
        click('View menu')
        click(f'{label} Renderer Diagnostics')

    def panel_action(label):
        click('Actions')
        click(f'{label} panel')

    def choose_section(label):
        current = editor.command('wait', frames=2)
        if 'Section picker' in current.get('nativeWidgets', {}):
            click('Section picker')
            click(f'Section option: {label}')
        else:
            click(f'Section tab: {label}')
        return editor.observe(f'{label} section', lambda state: state if state.get('diagnosticsSection') == label else None)

    def overview(display):
        return editor.observe(f'Overview shows the active {display} display', lambda state:
            state if state.get('diagnosticsOverview', {}).get('display') == display else None)

    def extent(value):
        return list(map(int, re.findall(r'\d+', value)))

    def window_details():
        def matches(state):
            context = state.get('diagnosticsWindowDetails')
            if state.get('diagnosticsSection') != 'Window' or not context:
                return None
            if (extent(context['client']) != state['nativeClientSize'] or
                extent(context['framebuffer']) != state['nativeFramebufferSize'] or
                extent(context['backBuffer']) != state['nativeFramebufferSize']):
                return None
            return state

        state = editor.observe('live Window details and completed back buffer', matches)
        assert state['diagnosticsWindowDetails']['uiScale'] == f"{state['styleScale'] * 100:.0f}%", state
        return state

    def capture_telemetry(name):
        path = editor.work / f'{name}.json'
        editor.command('telemetry', path=str(path))
        return json.loads(path.read_bytes())

    def check_presentation(report, telemetry):
        def vulkan_code(label):
            match = re.search(rf'^{label}: \S+ \((-?\d+)\)$', report, re.MULTILINE)
            assert match, report
            return int(match[1])

        assert 'Vulkan presentation (last published frame)' in report, report
        # SwapChainManager requests Mailbox when supported and falls back to FIFO.
        assert vulkan_code('Present mode') in (1, 2), report
        assert vulkan_code('Surface format') == telemetry['swapchainFormat'], report
        assert vulkan_code('Color space') == telemetry['swapchainColorSpace'], report
        count = telemetry['swapchainImages']
        assert re.search(rf'^Swapchain images: {count}$', report, re.MULTILINE), report
        image = re.search(rf'^Swapchain image: (\d+) of {count} \(zero-based index\)$', report, re.MULTILINE)
        assert image and 0 <= int(image[1]) < count, report
        generation = re.search(r'^Swapchain generation: (\d+)$', report, re.MULTILINE)
        assert generation and int(generation[1]) > 0, report
        return int(generation[1])

    def check_window_summary():
        def matches(state):
            summary = state.get('diagnosticsWindowDetails', {}).get('summary', {})
            return state if {'Display', 'Present mode'} <= summary.keys() else None

        state = editor.observe('display and present mode in the Window summary', matches)
        summary = state['diagnosticsWindowDetails']['summary']
        assert summary['Display'] and 'Unavailable' not in summary['Display'], summary
        if 'nativeMonitorRefreshHz' in state:
            assert summary['Display'].endswith(f" {state['nativeMonitorRefreshHz']} Hz"), summary
        present_mode = re.search(r'^Present mode: (\S+) \([12]\)$', state['diagnosticsClipboard'], re.MULTILINE)
        assert present_mode and summary['Present mode'] == present_mode[1], summary
        return state['nativeWidgets']

    def copy_window_details(name, through_actions=False, mode='Windowed'):
        native = window_details()
        telemetry = capture_telemetry(name)
        if through_actions:
            click('Actions')
        copied = click('Copy window details action' if through_actions else 'Copy window details')
        assert copied.get('diagnosticsClipboardCopies', 0) == native.get('diagnosticsClipboardCopies', 0) + 1, copied
        report = copied['diagnosticsClipboard']
        for label, size in [('Window client', native['nativeClientSize']),
                            ('Framebuffer', native['nativeFramebufferSize']),
                            ('Back buffer', native['nativeFramebufferSize'])]:
            match = re.search(rf'^{label}: (.+)$', report, re.MULTILINE)
            assert match and extent(match[1]) == size, (size, report)
        assert f"Editor UI scale: {native['styleScale'] * 100:.0f}%" in report, report
        assert native['nativeWindowDecorated'] == (mode == 'Windowed'), native
        assert not native['nativeWindowVisible'], native
        assert f'Window mode: {mode}\n' in report and 'Window visibility: Hidden\n' in report, report
        assert f"Windows window DPI: {native['nativeDpi']}\n" in report, report
        for label, key in [('Monitor mode', 'nativeMonitorMode'), ('Monitor work area', 'nativeMonitorWorkArea')]:
            if key in native:
                size = ' x '.join(map(str, native[key]))
                assert f'{label}: {size} screen units' in report, report
        if 'nativeMonitorRefreshHz' in native and 'nativeMonitorMode' in native:
            assert re.search(rf"^Monitor mode: .* at {native['nativeMonitorRefreshHz']} Hz$", report, re.MULTILINE), report
        assert 'Presentation status: Framebuffer and back buffer match' in report, report
        assert 'Device and session' in report and 'Render passes (last published frame)' not in report, report
        (editor.work / f'{name}.txt').write_text(report, encoding='utf-8')
        return check_presentation(report, telemetry)

    def geometry(state):
        return [*state['diagnosticsPosition'], *state['diagnosticsSize']]

    def presentation_history():
        report = editor.command('wait', frames=2)['diagnosticsClipboard']
        header = 'Recent presentation changes\n'
        assert header in report, report
        return [line for line in report.split(header, 1)[1].splitlines()
                if re.match(r'^(?:After submitted|Submitted) frame ', line)]

    def same_bounds(a, b):
        return all(abs(x - y) <= 1 for x, y in zip(a, b, strict=True))

    def float_panel(controls, action=view_action):
        action('Float')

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

    def expand_panel(controls, action=view_action):
        action('Expand')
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
        build = capture_telemetry('startup-telemetry')['build']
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
    tiny = editor.observe('Actions and section picker visible at minimum test size', lambda state:
        state if state.get('diagnosticsSize') == tiny_size and
        {'Section picker', 'Actions'} <= state.get('nativeWidgets', {}).keys() else None)
    picker, actions = (tiny['nativeWidgets'][label] for label in ('Section picker', 'Actions'))
    assert picker[0] < actions[0] and abs(picker[1] - actions[1]) <= 1, tiny
    editor.capture('diagnostics-tiny-header.png')
    click('Actions')
    editor.observe('copy and save appear directly in Actions', lambda state:
        {'Copy frame report', 'Save diagnostics report'} <= state.get('nativeWidgets', {}).keys())
    click('Copy frame report')
    report = editor.observe('copied diagnostics report', lambda state: state.get('diagnosticsClipboard'))
    assert all(field in report for field in ('Renderer Diagnostics', 'Window client', 'Framebuffer',
                                              'Pending graphics submissions at submit',
                                              'Latest retired graphics frame')), report
    retired = re.search(r'^Submitted frame: (\d+)$', report, re.MULTILINE)
    if retired:
        cpu = re.search(r'^Frame snapshot: (\d+)$', report, re.MULTILINE)
        assert cpu and int(retired[1]) <= int(cpu[1]), report
        assert 'GPU graphics span' in report and 'Measured GPU pass sum' in report, report
    frame_generation = check_presentation(report, capture_telemetry('frame-report-telemetry'))
    (editor.work / 'diagnostics-frame-report.txt').write_text(report, encoding='utf-8')

    choose_section('Window')
    assert copy_window_details('diagnostics-window-compact', through_actions=True) == frame_generation
    expand_panel(controls, panel_action)
    first_window = window_details()
    choose_section('Overview')
    wide_overview = overview('Lit')['nativeWidgets']
    assert wide_overview['Inspect timing'][0] > wide_overview['Inspect viewport'][0] + 300, wide_overview
    click('Inspect viewport')
    editor.observe('Overview opens Viewport', lambda state: state.get('diagnosticsSection') == 'Viewport')
    click('##DiagnosticRasterDisplay')
    click('Raster display: Normals')
    choose_section('Overview')
    overview('Normals')
    editor.capture('diagnostics-overview-debug-display.png')
    click('Return to Lit')
    overview('Lit')
    editor.capture('diagnostics-overview.png')
    click('Window details')
    assert copy_window_details('diagnostics-window-expanded') == frame_generation
    wide_summary = check_window_summary()
    assert wide_summary['Vulkan back buffer'][0] > wide_summary['Framebuffer'][0] > wide_summary['Window client'][0]
    assert abs(wide_summary['Vulkan back buffer'][1] - wide_summary['Framebuffer'][1]) <= 1, wide_summary
    editor.capture('diagnostics-window-details.png')
    click('Device and session')
    editor.capture('diagnostics-window-device-details.png')
    click('Device and session')
    choose_section('Timing')
    editor.capture('diagnostics-timing.png')
    choose_section('Window')
    panel_action('Restore')
    editor.observe('Actions returns to the compact Window section', lambda state:
        state if state.get('diagnosticsSize') == tiny_size and state.get('diagnosticsSection') == 'Window'
        and same_bounds(geometry(state), geometry(tiny)) else None)
    editor.command('diagnostics-size', size=[390, 520], position=[35, 130])
    choose_section('Overview')
    compact_overview = overview('Lit')['nativeWidgets']
    assert abs(compact_overview['Inspect timing'][0] - compact_overview['Inspect viewport'][0]) < 30, compact_overview
    assert compact_overview['Inspect timing'][1] > compact_overview['Inspect viewport'][1], compact_overview
    editor.capture('diagnostics-overview-compact.png')
    click('Inspect timing')
    editor.observe('compact Overview opens Timing', lambda state: state.get('diagnosticsSection') == 'Timing')
    choose_section('Overview')
    click('Window details')
    compact_summary = check_window_summary()
    assert compact_summary['Vulkan back buffer'][1] > compact_summary['Window client'][1], compact_summary
    editor.capture('diagnostics-window-compact.png')
    choose_section('Passes')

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
    choose_section('Window')
    resized_window = window_details()
    assert resized_window['nativeClientSize'] == smaller['nativeClientSize'], smaller
    resized_generation = copy_window_details('diagnostics-window-after-resize')
    assert resized_generation > frame_generation
    changes = presentation_history()
    old_extent = ' x '.join(map(str, first_window['nativeFramebufferSize']))
    new_extent = ' x '.join(map(str, resized_window['nativeFramebufferSize']))
    resize_change = (f'Generation {frame_generation} -> {resized_generation}, '
                     f'Back buffer {old_extent} px -> {new_extent} px')
    assert any(f'Swapchain recreated | {resize_change}' in change for change in changes), changes
    editor.command('wait', frames=8)
    assert copy_window_details('diagnostics-window-after-settle') == resized_generation
    assert presentation_history() == changes
    editor.observe('latest resize is previewed in the Window summary', lambda state:
        state.get('diagnosticsWindowDetails', {}).get('latestChange', '').startswith('Swapchain recreated'))
    click('Vulkan presentation')
    click('Monitor details')
    editor.observe('open details put the history below the fold', lambda state:
        'View changes' in state.get('nativeWidgets', {}) and 'Presentation changes' not in state['nativeWidgets'])
    click('View changes')
    editor.observe('View changes opens and reveals the native resize entry', lambda state:
        'Back to summary' in state.get('nativeWidgets', {}) and
        any(row['title'] == 'Swapchain recreated' and resize_change in row['description']
            for row in state.get('diagnosticsWindowDetails', {}).get('historyRows', [])))
    editor.capture('diagnostics-window-resize-history.png')
    click('Back to summary')
    editor.observe('Back to summary reveals the live Window metrics', lambda state:
        {'Display', 'Present mode'} <= state.get('diagnosticsWindowDetails', {}).get('summary', {}).keys())
    click('Monitor details')
    click('Vulkan presentation')
    click('Presentation changes')

    # Toggle the actual HWND decoration without raising the private test window.
    editor.command('window-decoration', decorated=False)
    transition = 'Window mode Windowed -> Borderless'
    editor.observe('native borderless transition', lambda state: state if
        not state.get('nativeWindowDecorated', True) and state['diagnosticsWindowDetails']['mode'] == 'Borderless'
        and transition in state['diagnosticsWindowDetails']['changes'] else None)
    copy_window_details('diagnostics-window-borderless', mode='Borderless')
    assert any(transition in change for change in presentation_history())
    click('Presentation changes')
    editor.capture('diagnostics-window-presentation-changes.png')
    click('Presentation changes')
    editor.command('window-decoration', decorated=True)
    copy_window_details('diagnostics-window-restored')
    original = window_details()
    original_position = original['nativeWindowPosition']
    offscreen = [original['nativeVirtualDesktopLeft'] - original['nativeClientSize'][0] - 100, original_position[1]]
    try:
        editor.command('window-position', position=offscreen)
        editor.observe('private Windows client is outside all monitor bounds', lambda state:
            state.get('nativeWindowPosition') == offscreen and 'nativeMonitorMode' in state)
        copy_window_details('diagnostics-window-offscreen')
        check_window_summary()
    finally:
        editor.command('window-position', position=original_position)
    check_filter(choose_section('Passes'), name)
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

    floating = float_panel(controls, panel_action)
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
    check_filter(expand_panel(controls, panel_action), name)
    panel_action('Dock')
    check_filter(docked_panel(dock_id, controls), name)
    check_selection(detail(name, False), first_details)
    editor.capture('diagnostics-redocked-pass.png')

    log_search = 'Diagnostics replay fixture'
    log_message = f'{log_search}: repeated warning\nFull message detail'
    editor.command('seed-diagnostics-logs')
    choose_section('Logs')
    log_panel = expand_panel(controls, panel_action)
    starting_size = log_panel['nativeClientSize']
    dpi = log_panel['styleScale']
    resize_expanded([max(1500, round(1100 * dpi)), max(900, round(620 * dpi))])
    click('Log search')
    editor.text(log_search)

    def logs_state(split, popup=None):
        def matches(state):
            log = state.get('diagnosticsLogs', {})
            if log.get('search') != log_search or log.get('matches') != 2 or log.get('split') != split:
                return None
            if popup is not None:
                detail = log.get('detail', {})
                if detail.get('popup') != popup or detail.get('message') != log_message or detail.get('occurrences') != 2:
                    return None
            return state

        return editor.observe('filtered Logs layout and selected message', matches)

    wide_logs = logs_state(True)
    row, = [label for label in wide_logs['nativeWidgets'] if label.startswith('Log row: ')]
    click(row)
    wide_detail = logs_state(True, False)
    assert wide_detail['nativeWidgets']['Copy message'][0] > wide_detail['nativeWidgets'][row][0], wide_detail
    sequence = wide_detail['diagnosticsLogs']['detail']['sequence']
    copied_log = click('Copy message')
    assert copied_log['diagnosticsClipboardCopies'] == wide_detail['diagnosticsClipboardCopies'] + 1, copied_log
    assert copied_log['diagnosticsClipboard'].endswith(log_message), copied_log
    editor.capture('diagnostics-wide-logs.png')

    resize_expanded(starting_size)
    panel_action('Restore')
    editor.command('diagnostics-size', size=compact_size, position=[35, 130])
    logs_state(False)
    click(row)
    narrow_detail = logs_state(False, True)
    assert narrow_detail['diagnosticsLogs']['detail']['sequence'] == sequence, narrow_detail
    editor.capture('diagnostics-compact-logs.png')
    editor.keys('Escape')

    print(f'Windows Diagnostics verified live presentation, viewport reset, grouped logs, reports, and {name} state.',
          flush=True)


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
        build, work, False, True, observe_navigation_widgets, observe_log_widgets)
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
