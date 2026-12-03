# Replay equipment telemetry offline

The standard and robotics-preview Windows packages include a doorway IFC model
and recorded readings for its hydraulic pressure and door contact. Use
PowerShell and the packaged executables to run this example offline from
either the installer or the portable ZIP. The editor uses the package's Windows
Vulkan prerequisites.

## Record and sample the readings

Run these commands from the installed or extracted package root, where
`BimRoboticsTwin.exe` and `VulkanSceneRenderer.exe` are located. Each run copies the
fixture into a fresh user project so the recording and model remain together
through an upgrade or uninstall.

```powershell
$runtime = (Get-Location).Path
$twin = Join-Path $runtime 'BimRoboticsTwin.exe'
$renderer = Join-Path $runtime 'VulkanSceneRenderer.exe'
$project = Join-Path $env:USERPROFILE "VulkanSceneRenderer-equipment-$([guid]::NewGuid().ToString('N'))"
New-Item -ItemType Directory -Path $project | Out-Null
Copy-Item -LiteralPath (Join-Path $runtime 'examples/equipment') -Destination $project -Recurse
$fixture = Join-Path $project 'equipment'
$model = Join-Path $fixture 'doorway.ifc'
$bindings = Join-Path $fixture 'doorway-equipment-bindings.json'
$readings = Join-Path $fixture 'doorway-equipment.jsonl'
$recording = Join-Path $project 'doorway-equipment.json'

& $twin ingest $model $readings $recording bim-equipment gateway-monotonic --equipment-bindings $bindings
if ($LASTEXITCODE -ne 0) { throw 'Equipment ingest failed.' }
& $twin verify $recording
if ($LASTEXITCODE -ne 0) { throw 'Equipment recording verification failed.' }
foreach ($timestamp in 4500000000, 5000000000) {
    & $twin sample $recording $timestamp
    if ($LASTEXITCODE -ne 0) { throw "Equipment sample failed at $timestamp ns." }
}
```

In the sampled JSON, `tracks` shows each reading's `event` and `stale`
flag. The two measurements use the same `gateway-monotonic` clock.

| Sample time (ns) | Hydraulic pressure | Door contact |
|---|---|---|
| 4,500,000,000 | Missing, stale | Open, stale |
| 5,000,000,000 | 32.5 kPa, good and fresh | Closed, good and fresh |

## Review the outage and recovery

```powershell
& $renderer --model $model --bim-twin-replay $recording --bim-twin-time-ns 4500000000 `
  --camera-position 3.2 4.8 7.2 --camera-target 0 1.48 0 `
  --asset-cache-dir (Join-Path $project 'cache')
```

The editor opens paused at the outage. In **BIM Twin Replay**, inspect the
pressure and contact rows, then move the timeline to its end to see the
recovery. The slider shows elapsed time from the first reading, so the two
source times correspond to 3.5 and 4.0 seconds on the slider.

Keep the copied IFC with the recording. The editor verifies the model's
fingerprint when reopening it.
