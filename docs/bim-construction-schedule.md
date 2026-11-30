# BIM construction schedule playback

Open one IFC model and go to **Scene Controls → BIM → Construction Schedule**
beside **Phase Timeline**. Browse to a local CSV and select **Import schedule**.
Enable playback, scrub the **Review date**, and select **Planned** or **Actual**
to show that track in the viewport. The task table reports both tracks at the
current date. Select a task to see its dates, mapping diagnostics, and the
occurrences you can jump to.

The schedule applies a visibility filter on top of the current BIM view. It
keeps existing storey, phase, layer, and viewpoint visibility rules in effect.
**Exit playback** restores the underlying view. Task data and the selected
date stay available so you can resume the review.

## Schedule CSV

Use this exact header and one row per task. Files may use the normal CSV quoting
rules for commas and quotes. Dates are Gregorian calendar days in `YYYY-MM-DD`
format, independent of time zones. Planned dates are required. Leave either
actual date blank when the date is unknown.

```csv
task_id,action,planned_start,planned_finish,actual_start,actual_finish,bindings
Install wall,install,2026-01-02,2026-01-08,2026-01-03,2026-01-12,1AAAAAAAAAAAAAAAAAAAAA
Temporary access,temporary,2026-01-04,2026-01-10,,,2AAAAAAAAAAAAAAAAAAAAA
```

- **Task ID** is a unique, visible identifier. Use `install`, `remove`, or
  `temporary` for the action. A finish date must be on or after its start date.
- **Bindings** are IFC GUIDs in the active source. To qualify a reused GUID,
  append `|` and the occurrence's source ID from BIM inspection. Use `;` between
  multiple bindings for one task. Unmapped or ambiguous references are reported
  in the table. Resolved bindings in the same task can still participate.
- An invalid header, date, task, or duplicate ID reports the CSV row. The
  currently loaded schedule stays available after a failed import.

## Visibility at a date

| Action | Effective boundary |
| --- | --- |
| Install | Present starting on the finish date. |
| Remove | Absent starting on the start date. |
| Temporary | Present from the start date through the day before the finish date. |

The latest effective permanent action determines presence. Removal wins when
installation and removal take effect on the same date. Before the first
permanent action, an occurrence starts present if that action is removal and
absent if it is installation. An active temporary task adds presence during its
interval. An occurrence with only temporary tasks is absent outside those
intervals. Unscheduled occurrences keep their underlying visibility.

With **Actual** selected, any bound task missing a start or finish date makes
that occurrence's presence **Unknown**. Its underlying visibility is retained.
The task table likewise shows **Unknown** for a task with incomplete actual
dates.

## Save and reopen

Use **File → Save Project** to store the schedule, its task bindings, and the
selected date, track, and playback state. The project stores the imported data,
so you can reopen it after moving the CSV. The schedule is tied to the recorded
IFC source key and fingerprint. A missing or revised IFC suspends playback
until the original revision is present or you import a schedule against the new
model. The saved base visibility remains available when playback ends.

## Verification fixture

The [schedule fixture](../tests/fixtures/measurement/bim-construction-schedule.csv)
covers overlapping installation and removal, a temporary element, late work,
missing actual completion, and an unmapped GUID. The `bim_construction_schedule_tests`
and `review_project_tests` targets verify date boundaries, CSV validation, and
project round-tripping.

Run the native Windows replay from a Visual Studio developer shell with a Ninja
Release build. It exercises planned and actual dates, task selection, the
visibility filter, exit and restore, and reopening after the CSV is moved.

```powershell
$env:VK_LAYER_PATH = "$env:VULKAN_SDK/Bin"
python tests/validation/bim_construction_schedule_windows_runtime_regression.py `
  --build-dir out/build/windows-release --output-dir out/schedule-review
```
