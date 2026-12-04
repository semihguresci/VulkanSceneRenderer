"""Replay an IFC construction schedule in the native Windows Release editor.

Run from the Visual Studio developer shell with Vulkan validation available.
The private renderer probe injects ordinary timeline requests and observes the
visible BIM draw mask and task display. The production project code saves and
restores the timeline together with the independent BCF visibility settings.
"""

import argparse
import json
import os
from pathlib import Path
from shutil import copyfile
from tempfile import mkdtemp

from keyboard_review_windows_runtime_regression import compile_copy, replace_once
from review_project_windows_runtime_regression import REPO, ReviewEditor, digest, link_probe, release_ninja


SHELL = '1AAAAAAAAAAAAAAAAAAAAA'
ACCESS = '2AAAAAAAAAAAAAAAAAAAAA'
FITOUT = '0AAAAAAAAAAAAAAAAAAAAA'
ALL_GUIDS = {SHELL, ACCESS, FITOUT}
FIXTURES = REPO / 'tests/fixtures/measurement'

REQUEST = r'''
  auto request = gui.consumeBimConstructionScheduleUiRequests();
  static unsigned sequence = 1;
  std::ifstream input("project-request-" + std::to_string(sequence) + ".json");
  const bool probe = input.is_open();
  using Json = nlohmann::json;
  std::string action, error;
  if (probe) {
    try {
      const auto data = Json::parse(input);
      action = data.at("action").get<std::string>();
      if (action == "import") {
        request.importPath = data.at("path").get<std::string>();
      } else if (action == "set") {
        if (data.contains("track")) {
          const auto track = data.at("track").get<std::string>();
          if (track != "planned" && track != "actual") throw std::runtime_error("Unknown test track");
          request.track = track == "planned" ? util::BimScheduleTrack::Planned : util::BimScheduleTrack::Actual;
        }
        if (data.contains("date")) request.activeDate = util::ParseBimScheduleDate(data.at("date").get<std::string>());
        if (data.contains("enabled")) request.enabled = data.at("enabled").get<bool>();
      } else if (action == "jump") {
        if (!playback.document || !playback.sourceAvailable)
          throw std::runtime_error("No resolved construction schedule");
        const auto& tasks = playback.document->tasks;
        const auto row = std::ranges::find(tasks, data.at("task").get<std::string>(), &util::BimScheduleTask::id);
        if (row == tasks.end()) throw std::runtime_error("Unknown test task");
        const auto& targets = playback.taskTargets.at(static_cast<size_t>(row - tasks.begin())).objects;
        if (targets.size() != 1) throw std::runtime_error("The test task must have one jump target");
        request.selectObjectIndex = targets.front();
      } else if (action == "base-hide") {
        ui::ViewpointComponentVisibility visibility;
        visibility.exceptions.push_back({.guid = data.at("guid").get<std::string>()});
        setBimViewpointVisibility(&visibility);
      } else if (action == "save-project") {
        saveReviewProject(util::pathFromUtf8(data.at("path").get<std::string>()));
      } else if (action == "close") {
        glfwSetWindowShouldClose(svc_.nativeWindow, GLFW_TRUE);
      } else if (action != "snapshot") {
        throw std::runtime_error("Unknown BIM schedule test action");
      }
    } catch (const std::exception& e) {
      error = e.what();
    }
  }
'''

OBSERVATION = r'''
  if (probe) {
    Json response{{"action", action}, {"error", error}, {"build", rendererBuildMetadata()},
                  {"loading", modelLoadPending()}, {"sourceAvailable", playback.sourceAvailable},
                  {"hasScheduleMask", bool(playback.mask)}, {"ui", scheduleProbeUi},
                  {"objects", Json::object()}, {"selectedGuid", nullptr}, {"status", gui.statusMessage()}};
    if (subs_.bimManager && subs_.bimManager->hasScene()) {
      const auto& bim = *subs_.bimManager;
      const auto base = currentBimDrawFilter(false);
      const auto effective = currentBimDrawFilter();
      for (uint32_t index = 0; index < bim.objectData().size(); ++index) {
        const auto metadata = bim.metadataForObject(index);
        if (!metadata || metadata->guid.empty()) continue;
        auto& counts = response["objects"][std::string(metadata->guid)];
        if (counts.is_null()) counts = {{"fragments", 0}, {"base", 0}, {"effective", 0}};
        counts["fragments"] = counts.at("fragments").get<unsigned>() + 1;
        counts["base"] = counts.at("base").get<unsigned>() +
            (bimObjectVisibleByLayer(index) && bim.objectMatchesFilter(index, base) ? 1 : 0);
        counts["effective"] = counts.at("effective").get<unsigned>() +
            (bimObjectVisibleByLayer(index) && bim.objectMatchesFilter(index, effective) ? 1 : 0);
      }
      if (const auto selected = bim.metadataForObject(selectedBimObjectIndex_))
        response["selectedGuid"] = std::string(selected->guid);
    }
    std::ofstream output("project-response-" + std::to_string(sequence++) + ".json", std::ios::binary);
    output << response.dump() << '\n';
  }
'''

UI_OBSERVATION = r'''
  const auto taskState = [](util::BimScheduleTaskState status) {
    switch (status) {
      case util::BimScheduleTaskState::Pending: return "Pending";
      case util::BimScheduleTaskState::InProgress: return "In progress";
      case util::BimScheduleTaskState::Complete: return "Complete";
      case util::BimScheduleTaskState::Unknown: return "Unknown";
    }
    return "";
  };
  using Json = nlohmann::json;
  scheduleProbeUi = {{"file", state.sourcePath}, {"diagnostic", state.diagnostic},
                     {"error", state.diagnosticIsError}, {"enabled", state.enabled}, {"canEnable", state.canEnable},
                     {"track", state.track == util::BimScheduleTrack::Planned ? "planned" : "actual"},
                     {"date", state.activeDate ? Json(util::FormatBimScheduleDate(*state.activeDate)) : Json(nullptr)},
                     {"rows", Json::object()}};
  for (const auto& row : state.rows)
    scheduleProbeUi["rows"][row.taskId] = {{"mapping", row.mapping}, {"planned", taskState(row.plannedState)},
                                           {"actual", taskState(row.actualState)}, {"targets", row.targets}};
'''


def compile_probe(ninja, build, work):
    unit = REPO / 'src/renderer/core/RendererFrontendConstructionSchedule.cpp'
    includes = ('#include "Container/renderer/core/RendererBuildMetadata.h"\n'
                '#include <GLFW/glfw3.h>\n#include <nlohmann/json.hpp>\n')
    code = unit.read_text(encoding='utf-8')
    code = replace_once(code, 'namespace {\n', 'namespace {\nnlohmann::json scheduleProbeUi = nlohmann::json::object();\n')
    code = replace_once(code, '  const auto request = gui.consumeBimConstructionScheduleUiRequests();\n', REQUEST)
    anchor = '\n}\n\nvoid RendererFrontend::resolveConstructionScheduleTasks() {\n'
    code = replace_once(code, anchor, OBSERVATION + anchor)
    anchor = '  subs_.guiManager->setBimConstructionScheduleUiState(std::move(state));\n'
    code = replace_once(code, anchor, UI_OBSERVATION + anchor)
    target = 'src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/' + unit.name + '.obj'
    return compile_copy(ninja, build, work, unit, includes + code, target)


def make_ifc(destination):
    # Reuse three mapped faces and placements from the ruler fixture.
    text = (FIXTURES / 'ruler-millimetres.ifc').read_text(encoding='utf-8')
    text = replace_once(text, "IFCPROJECT('0AAAAAAAAAAAAAAAAAAAAA'", "IFCPROJECT('0BBBBBBBBBBBBBBBBBBBBB'")
    text = replace_once(text, "IFCBUILDINGELEMENTPROXY('3AAAAAAAAAAAAAAAAAAAAA'",
                        "IFCBUILDINGELEMENTPROXY('0AAAAAAAAAAAAAAAAAAAAA'")
    for anchor, label in zip(('Anchor A', 'Anchor B', 'Anchor C'), ('Shell', 'Temporary access', 'Fitout'), strict=True):
        text = replace_once(text, f"'{anchor}'", f"'{label}'")
    destination.write_text(text, encoding='utf-8')


def wait_loaded(editor, expected_revision, require_schedule=False):
    state = editor.state('IFC schedule fixture loaded', lambda value:
                         not value['loading'] and set(value['objects']) == ALL_GUIDS and
                         (not require_schedule or value['sourceAvailable']))
    build = state['build']
    assert build['configuration'] == 'Release', build
    if expected_revision:
        assert build['revision'].startswith(expected_revision) and not build['revision'].endswith('-dirty'), build
    return state


def verify_visibility(state, visible, baseline=ALL_GUIDS):
    assert set(state['objects']) == ALL_GUIDS, state
    for guid, item in state['objects'].items():
        count = item['fragments']
        assert count > 0, (guid, item)
        assert item['base'] == (count if guid in baseline else 0), (guid, item, state)
        assert item['effective'] == (count if guid in visible else 0), (guid, item, state)


def play(editor, track, expected):
    observed = {}
    for day, visible in expected.items():
        date = f'2026-01-{day:02}'
        state = editor.command('set', track=track, date=date, enabled=True)
        assert state['ui']['date'] == date and state['ui']['enabled'] and state['ui']['track'] == track, state
        verify_visibility(state, visible)
        observed[date] = sorted(visible)
    return observed


def exercise(probe, work, expected_revision):
    ifc = work / 'schedule-occurrences.ifc'
    schedule = work / 'tasks.csv'
    project = work / 'timeline.vsrproject'
    make_ifc(ifc)
    source_hash = digest(ifc)
    copyfile(FIXTURES / 'bim-construction-schedule.csv', schedule)
    (work / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    environment = {**os.environ, 'VK_LAYER_SETTINGS_PATH': str(work), 'VK_LOADER_DEBUG': 'layer',
                   'VK_LOADER_LAYERS_DISABLE': '~implicit~'}
    options = ['--hidden', '--validation', '--width', '1280', '--height', '830', '--msaa', '1',
               '--no-taa', '--no-bloom', '--no-ddgi', '--no-ray-query', '--no-native-ray-cache',
               '--render-technique', 'deferred-raster', '--sky', 'plain', '--asset-cache-dir', str(work / 'cache')]

    def start(label, flag, path):
        return ReviewEditor(probe, work / label, environment,
                            [*options, '--review-recovery-dir', str(work / (label + '-recovery')), flag, str(path)])

    base_after_override = {SHELL, ACCESS}
    editor = start('author', '--bim-model', ifc)
    try:
        initial = wait_loaded(editor, expected_revision)
        verify_visibility(initial, ALL_GUIDS)
        imported = editor.command('import', path=str(schedule))
        assert imported['sourceAvailable'] and not imported['ui']['enabled'] and imported['ui']['canEnable'], imported
        rows = imported['ui']['rows']
        assert len(rows) == 5 and '1 unmapped' in rows['Unmapped task']['mapping'], rows
        assert not rows['Unmapped task']['targets'], rows
        assert all(len(row['targets']) == 1 and row['mapping'] == '1 / 1 bound'
                   for name, row in rows.items() if name != 'Unmapped task'), rows
        verify_visibility(imported, ALL_GUIDS)

        # Spell out the expected half-open temporary interval and the ordering
        # of removal at start and installation at finish. The test never calls
        # the schedule evaluator to generate its expected masks.
        planned = play(editor, 'planned', {
            3: {SHELL}, 4: {SHELL, ACCESS}, 5: {SHELL, ACCESS}, 6: {ACCESS}, 7: {ACCESS},
            8: {SHELL, ACCESS}, 9: {SHELL, ACCESS}, 10: {SHELL}, 11: {SHELL},
            12: {SHELL, FITOUT}, 13: {SHELL, FITOUT},
        })
        actual = play(editor, 'actual', {
            4: {SHELL, FITOUT}, 5: ALL_GUIDS, 6: ALL_GUIDS,
            9: ALL_GUIDS, 10: {ACCESS, FITOUT}, 11: {ACCESS, FITOUT},
            12: {SHELL, FITOUT}, 13: {SHELL, FITOUT},
        })
        compare = editor.command('set', date='2026-01-08')
        records = compare['ui']['rows']
        assert (records['Install shell']['planned'], records['Install shell']['actual']) == ('Complete', 'In progress'), records
        assert records['Fitout awaiting finish']['actual'] == 'Unknown', records
        editor.command('set', date='2026-01-13')
        jumped = editor.command('jump', task='Install shell')
        assert jumped['selectedGuid'] == SHELL, jumped

        # An unknown task preserves the underlying visibility, even when
        # that underlying visibility is an explicit BCF exception.
        editor.command('base-hide', guid=FITOUT)
        combined = editor.command('set', date='2026-01-10')
        verify_visibility(combined, {ACCESS}, base_after_override)
        stopped = editor.command('set', enabled=False)
        assert not stopped['hasScheduleMask'] and not stopped['ui']['enabled'], stopped
        verify_visibility(stopped, base_after_override, base_after_override)
        resumed = editor.command('set', enabled=True)
        verify_visibility(resumed, {ACCESS}, base_after_override)
        editor.command('save-project', path=str(project))
        editor.close()
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)

    manifest = json.loads(project.read_text(encoding='utf-8'))
    assert manifest['version'] == 9, manifest
    stored = manifest['constructionSchedule']
    assert (stored['date'], stored['track'], stored['enabled']) == ('2026-01-10', 'actual', True), stored
    assert len(stored['tasks']) == 5 and stored['sourceRevision']['sha256'] == source_hash, stored
    assert any(entry['key'] == stored['sourceKey'] and entry['kind'] == 'bimModel' for entry in manifest['sources']), manifest

    # Remove the imported path without touching the repository fixture. The
    # next editor must use the typed schedule embedded in the review project.
    schedule.replace(editor.work / 'original-tasks.csv')
    reopened = start('reopened', '--review-project', project)
    try:
        restored = wait_loaded(reopened, expected_revision, require_schedule=True)
        ui = restored['ui']
        assert (ui['file'], ui['date'], ui['track'], ui['enabled']) == (
            'Saved project schedule', '2026-01-10', 'actual', True), ui
        assert '1 unmapped' in ui['rows']['Unmapped task']['mapping'], ui
        assert ui['rows']['Fitout awaiting finish']['actual'] == 'Unknown', ui
        verify_visibility(restored, {ACCESS}, base_after_override)
        stopped_after_open = reopened.command('set', enabled=False)
        verify_visibility(stopped_after_open, base_after_override, base_after_override)
        reopened.close()
    finally:
        if reopened.process.poll() is None:
            reopened.process.kill()
            reopened.process.wait(30)

    assert digest(ifc) == source_hash
    (work / 'proof-summary.json').write_text(json.dumps({
        'build': initial['build'], 'ifcSha256': source_hash, 'projectSha256': digest(project),
        'plannedVisibleGuids': planned, 'actualVisibleGuids': actual, 'jumpSelectedGuid': jumped['selectedGuid'],
        'unmappedTask': rows['Unmapped task']['mapping'], 'reopenedVisibility': restored['objects'],
        'baseVisibilityRecoveredAfterExit': stopped_after_open['objects'],
    }, indent=2) + '\n', encoding='utf-8')
    print('Verified planned and actual boundary visibility, unmapped task, jump, exit and project reopen.')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', required=True, type=Path)
    parser.add_argument('--output-dir', required=True, type=Path)
    parser.add_argument('--probe-exe', type=Path, help='Reuse a matching private test executable')
    parser.add_argument('--expected-revision', help='Require a clean renderer build at this commit or prefix')
    args = parser.parse_args()
    if os.name != 'nt':
        raise RuntimeError('This check requires Windows')
    output = args.output_dir.resolve()
    output.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='construction-schedule-', dir=output))
    print(f'Evidence {work}', flush=True)
    build = args.build_dir.resolve(strict=True)
    ninja = release_ninja(build)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else link_probe(
        ninja, build, work, [compile_probe(ninja, build, work)])
    exercise(probe, work, args.expected_revision)


if __name__ == '__main__':
    main()
