# BIM editor desktop qualification

The native desktop replays open the same millimetre-authored IFC at a
1440 × 1080 framebuffer. At 150% scaling the initial scene area is 867 × 962
pixels on both Win32 and X11. The tests select the same authored elements
through the BIM list and through rendered pixels. Two vertex snaps on
Anchor B create a 1.000 m ruler. Editing its second endpoint changes it to
1.250 m. Undo restores 1.000 m and both original IFC source anchors.
The replay moves the dock splitter, resizes the native window three times,
and checks that a fresh process restores the chosen element, the ruler,
and the separately persisted dock layout. [Shared fixture and camera](../tests/validation/bim_editor_qualification_fixture.py)

## Measured configuration

The host uses an AMD Ryzen 9 3900X. The Win32 replay used Windows 11 build
26300, MSVC 19.51 and an RTX 2080 SUPER with Vulkan validation. Both attached
Windows displays reported 144 DPI. The 96 DPI replay option is available for
a Windows display with 100% scaling. The Linux replays used Xvfb over WSL2,
GNU 15.2 and Mesa llvmpipe with LLVM 21.1.8 and Vulkan validation. They
exercised X11 at both 96 and 144 DPI.

| Native review | First frame | Click to observed BIM selection | Active CPU frame p95 | Idle / active resident memory |
| --- | ---: | ---: | ---: | ---: |
| Win32 at 150% | 49.23 s | 151 ms | 7.77 ms from 120 frames | 433 / 472 MiB |
| X11 at 100% | 52.23 s | 198 ms | 170.62 ms from 91 frames | 3,362 / 3,369 MiB |
| X11 at 150% | 53.77 s | 160 ms | 167.84 ms from 92 frames | 3,358 / 3,366 MiB |

First-frame observations include renderer and environment initialization.
The recorded click interval includes observation polling. Retain the raw
frame history when comparing repeated runs on the same display and driver.

## Reproduce the native BIM review

Use a Ninja Release build with the Vulkan validation layer and Python with
Pillow and NumPy. Run the Windows replay from a Visual Studio developer shell.
Its `--dpi` option verifies the monitor DPI reported by Win32. The Linux
replay sets `Xft.dpi` on its private X11 root window and checks the scale
reported by the editor. It exercises both 100% and 150% by default.

```powershell
python -B tests/validation/bim_editor_windows_runtime_regression.py `
  --build-dir out/build/windows-release --output-dir out/bim-editor-win --dpi 144
```

```bash
xvfb-run -a -s '-screen 0 1700x1200x24 -nolisten tcp' \
  python3 -B tests/validation/bim_editor_x11_runtime_regression.py \
  --build-dir out/build/linux-release --output-dir out/bim-editor-x11
```

Both replays write the input and selection witnesses, timing samples,
screenshots and the reopened project to their output folders. For a build
with a known revision, pass its exact reported revision with
`--expected-revision`.

## Reproduce the four-preview measurements

The camera benchmark uses the same IFC. It compares a plain editor run
and a run with four RGB snapshots from local files. The snapshots use the
raw camera adapter format with distinct acquisition timestamps and known
colours. It checks the presented timestamps and actual preview pixels in
the window PNG. Each tile uploads one image per in-flight slot. The steady
frames reuse those slots. The benchmark records the first observed frame,
resident memory, warm frame distributions and the CPU readback phase, with
one window PNG readback at the end of each run.

```powershell
python -B tests/validation/bim_editor_camera_qualification.py `
  --renderer out/build/windows-release/VulkanSceneRenderer.exe --output out/bim-editor-cameras
```

On Linux, use the Release executable without `.exe` and run the same
command under Xvfb. The Camera player needs no ROS installation, stream
server or inference provider for this replay. The native A2UI local binding
and four decoded streams have separate replays. The Windows offline A2UI
run on the same IFC changed the displayed bound value from 8.4 ms to 7.6 ms
while preserving the active selector and its keyboard focus.
[Offline A2UI workflow](a2ui-editor-surfaces.md) ·
[Four-stream decoded playback](https://github.com/semihguresci/VulkanSceneRenderer/pull/659)

| Preview run | CPU frame p50 / p95 / p99 | CPU readback phase p95 | First frame | Resident near capture |
| --- | ---: | ---: | ---: | ---: |
| Win32, idle | 4.07 / 4.58 / 4.62 ms | 0.0033 ms | 30.07 s | 473.3 MiB |
| Win32, four previews | 3.84 / 4.55 / 4.85 ms | 0.0033 ms | 1.49 s | 425.9 MiB |
| X11, idle | 118.25 / 122.76 / 124.65 ms | 0.0691 ms | 49.13 s | 3,294.4 MiB |
| X11, four previews | 120.23 / 124.94 / 126.02 ms | 0.0806 ms | 22.04 s | 2,950.6 MiB |

Each row contains 40 warm frame samples. The four-preview process ran
second on each platform. Startup and resident memory observations include
the effects of initialization and cache state. Both active runs submitted
eight buffer-to-image copies totalling 327,680 bytes.
The single final window PNG in each phase read back 6,220,800 raw RGBA bytes
after the warm timing samples were recorded.

## Offline Windows package

The inspected `0.470.2` dataset editor release contains 132,307,495 bytes of
staged files, about 126.2 MiB. Its installer is 85,729,307 bytes and its
portable ZIP is 92,496,416 bytes. The matching smoke installer built from
`769872699e71bc9218340a02e35f62aad6ac5247` installed 311 files totalling
136,877,428 logical bytes, about 130.5 MiB, in a fresh directory on the
development host. The test removed the smoke installation and verified the
ordinary app registration. The packaged ImGui notice now includes the two
embedded-font attributions. The package guide lists prerequisites, build
steps, and offline diagnosis.
[Packaging instructions](build-and-test.md#windows-release-package) ·
[Package verification](https://github.com/semihguresci/VulkanSceneRenderer/pull/649) ·
[Editor licenses](third-party-notices.md#editor-components-and-fonts)
