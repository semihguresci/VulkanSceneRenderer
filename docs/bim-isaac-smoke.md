# Validate a BIM robot replay in Isaac Sim and Isaac Lab

The smoke test uses a small project-authored IFC scene with a floor and two
walls. The native simulator records a short drive and turn. A portable USD
replay retains the actual pose samples, metric geometry, IFC GUIDs, material
bindings and collision proxies. It uses a visual robot proxy for pose playback.
[BIM OpenUSD stage contract](robotics-openusd.md)

## Prepare the portable bundle

Build the native CPU tools with physics enabled. This step uses the regular
repository build and requires no Isaac SDK or rendering device.

```powershell
$build = 'out/build/isaac-smoke'
cmake --preset windows-release -B $build -DENABLE_PHYSICS=ON
cmake --build $build --config Release --target BimRoboticsUsd BimRoboticsSim BimRoboticsCollision
python -B tests/validation/robotics_isaac_smoke.py prepare `
    --exporter "$build/BimRoboticsUsd.exe" --simulator "$build/BimRoboticsSim.exe" `
    --collision "$build/BimRoboticsCollision.exe" --bundle out/isaac-corner-bundle
```

On Linux, use the Linux Release preset and executable names without `.exe`.
Keep the entire bundle together when copying it to another host. Its manifest
records the native tool hashes, input and payload hashes, sample ticks and
commands for reference. The archived IFC adds a red material and rotates one
wall's local frame while preserving its world bounds. New bundles use version
2, which adds a ray striking the X wall at an angle. Version 1 bundles still
run with their original four rays. `replay.usda` composes the neighboring
`scene.usda` by relative path. With physics enabled,
`ctest -R '^robotics_isaac_compare_tests$'`
exercises native preparation and relocation as part of the CPU validation suite.

## Compare in OpenUSD

Use a Python environment containing `usd-core`. This checks scale, the
composed stage, material bindings and semantic labels, and compares all USD
replay samples with the native trajectory. It checks each authored semantic
kind and class label against the expected classification of its IFC product.
It casts the bundle's rays against the actual USD collider triangles and
compares the nearest front-facing hit,
distance, and signed normal with the native result. The angled ray hits a
different X-wall triangle from the perpendicular ray. Archived payload
fingerprints are checked against the manifest. [OpenUSD triangle intersection](https://openusd.org/dev/api/class_gf_ray.html)

```powershell
python -B tests/validation/robotics_isaac_smoke.py check `
    --bundle out/isaac-corner-bundle --backend openusd --output-dir out/isaac-corner-openusd
```

## Compare in the simulator

Use Isaac Sim 6.2.0 and, for the Lab comparison, the matching Isaac Lab 3.0 GA
environment. NVIDIA's version and device requirements apply to the host that
runs the comparison. Copy the bundle and use a new output directory per run.
[Version compatibility](https://docs.isaacsim.omniverse.nvidia.com/6.2.0/installation/compatibility.html) · [Host requirements](https://docs.isaacsim.omniverse.nvidia.com/6.2.0/installation/requirements.html)

Run the Isaac Sim check with the simulator's Python launcher. On Windows:

```powershell
& 'C:/isaacsim/python.bat' tests/validation/robotics_isaac_smoke.py check `
    --bundle out/isaac-corner-bundle --backend isaac-sim --output-dir out/isaac-corner-sim
```

Use `python.sh` in a Linux Isaac Sim installation. For the Isaac Lab check,
set up Lab 3.0.0 with Isaac Sim. When installing the Lab wheel, include the
`isaacsim` extra and use the dependency overrides in the versioned installation
guide. Run the same script in that Python environment with `--backend isaac-lab`.
The Lab mode starts Kit through Isaac Lab and checks the authored PhysX scene.
[Isaac Sim standalone Python](https://docs.isaacsim.omniverse.nvidia.com/6.2.0/python_scripting/manual_standalone_python.html) · [Isaac Lab 3.0.0 setup with Isaac Sim](https://isaac-sim.github.io/IsaacLab/v3.0.0/source/isaaclab/installation.html#installing-the-isaacsim-extra)

Complete the SDK's first launch and review and accept the NVIDIA license
before running the smoke test. The worker runs without interactive input.
[Isaac Sim first-launch setup](https://docs.isaacsim.omniverse.nvidia.com/6.2.0/installation/install_python.html#running-isaac-sim)

The receipt records the normalized Isaac Sim release and the raw Kit version.
NVIDIA's 6.2.0 Windows and Linux x86-64 standalone archives and app wheels
carry the runtime stamp `6.2.0-rc.14+release.52805.02189a84.gl`. The test
recognizes this exact stamp as 6.2.0 GA.
[Isaac Sim 6.2.0 release](https://github.com/isaac-sim/IsaacSim/releases/tag/v6.2.0) · [Standalone installer downloads](https://docs.isaacsim.omniverse.nvidia.com/6.2.0/installation/download.html#latest-release) · [NVIDIA app wheel index](https://pypi.nvidia.com/isaacsim-app/)

The simulator checks query world-space robot poses at the selected timeline
times. Real PhysX rays must hit the expected wall and slab proxies at the
native distances and miss in the open direction. Each hit must carry a finite
world-space normal whose signed components match the native witness within
`2e-5`. Collider ownership maps each hit to its original IFC GUID. The semantic
camera check verifies that Replicator consumes the authored class labels.
[Semantic label schema](https://nvidia.github.io/simready-foundation/latest/guides/semantic_labels/semantic_labels.html)

The harness configures DLSS Quality for the 256×256 camera in both SDK backends.
The receipt records the setting read back from Kit. NVIDIA documents edge
artifacts at small resolutions in the default Performance mode. [Replicator camera settings](https://docs.isaacsim.omniverse.nvidia.com/6.2.0/replicator_tutorials/tutorial_replicator_getting_started.html)

`result.json` identifies the backend, bundle digest, comparison results,
and any failure. For simulator runs, `sdk-process.log` captures Kit output and
`sdk/` holds the runtime report and camera evidence. A successful result requires
the worker to exit successfully and leave matching bundle fingerprints, pose and
collision witnesses, and camera artifacts. The parent verifies the robot's
saved world transform, including all three oriented axes and the translation,
against the native replay pose. It also checks the camera resolution and DLSS
Quality readback. The parent compares the saved OpenUSD
and PhysX hit distances, world positions, and signed normals with the native
collision witnesses. An OpenUSD hit must report a triangle index, and a miss must
carry empty hit fields. The verifier checks the artifact hashes, compares the
PNG pixels with the saved RGB channels, and recomputes
the center-region red-wall counts and median color from the saved frames and
semantic label map. The default SDK timeout is 900 seconds. Use `--timeout`
to allow a longer startup. A missing SDK returns exit code 77 with status
`unavailable`.

## Verify saved simulator evidence

Copy the unchanged input bundle and the complete SDK check output directory
to the review machine. Use standard Python to verify the saved comparison
without an Isaac SDK or GPU on that machine.

```powershell
python -B tests/validation/robotics_isaac_smoke.py verify-sdk-evidence `
    --bundle out/received-corner-bundle --backend isaac-sim --evidence-dir out/received-corner-sim
```

Use `--backend isaac-lab` for its corresponding output directory. The
verifier checks that the parent result and SDK receipt agree, verifies the
manifest and local input bytes, and rechecks product labels, poses, collision,
and camera evidence. The receipt retains the original stage path from the SDK
host.
The verification uses the transferred bundle and writes no output files.
