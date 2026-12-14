[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$BuildDirectory,
    [Parameter(Mandatory)][ValidateSet('baseline', 'media')][string]$Profile,
    [string]$Configuration = 'Release',
    [ValidateRange(1, 64)][int]$Parallel = 4,
    [string]$VideoFixtures
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'RequiredCtests.ps1')
$build = (Resolve-Path -LiteralPath $BuildDirectory).Path
$source = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../..')).Path
$revision = git -C $source rev-parse HEAD
if ($LASTEXITCODE) { throw 'Cannot identify the source checkout.' }
$evidence = Join-Path $build "product-validation/$Profile"
New-Item -ItemType Directory -Force -Path $evidence | Out-Null
$options = [ordered]@{}
foreach ($line in Get-Content -LiteralPath (Join-Path $build 'CMakeCache.txt')) {
    if ($line -match '^(ENABLE_\w+|CMAKE_BUILD_TYPE|CMAKE_GENERATOR|CMAKE_CXX_COMPILER|SLANGC_EXECUTABLE|CMAKE_HOME_DIRECTORY):\w+=(.*)$') {
        $options[$Matches[1]] = $Matches[2]
    }
}
if ((Resolve-Path -LiteralPath $options.CMAKE_HOME_DIRECTORY).Path -ne $source) {
    throw 'Build directory belongs to another checkout.'
}
if ($options.ENABLE_TESTS -ne 'ON' -or ($options.CMAKE_BUILD_TYPE -and $options.CMAKE_BUILD_TYPE -ne $Configuration)) {
    throw "Expected a $Configuration test build."
}

$mediaCases = @()
if ($Profile -eq 'baseline') {
    # A failed rerun must never leave the previous qualification in CI uploads.
    $destination = Join-Path $evidence 'shader-abi'
    New-Item -ItemType Directory -Force -Path $destination | Out-Null
    '{"status":"unqualified"}' | Set-Content -LiteralPath "$destination/coverage.json" -Encoding utf8
    if ($options.ENABLE_VIDEO_DECODER -ne 'OFF' -or $options.ENABLE_VIDEO_ENCODER -ne 'OFF') {
        throw 'Use the baseline profile with both optional video backends disabled.'
    }
    $googleTests = @(
        'launch_request_tests', 'render_technique_registry_tests',
        'edit_history_tests', 'review_project_tests', 'review_project_recovery_tests',
        'ifc_quantity_tests', 'bim_takeoff_tests', 'review_handoff_tests',
        'scene_graph_edit_tests', 'scene_edit_history_tests', 'transform_gesture_lifecycle_tests',
        'gltf_scene_instancing_tests', 'gltf_scene_selection_tests', 'gltf_material_mapping_tests',
        'material_binding_authoring_tests', 'texture_resource_lifecycle_tests',
        'gltf_texture_resource_references_tests', 'scene_provider_extraction_tests',
        'screenshot_capture_recorder_tests', 'resource_pipeline_registry_tests'
    )
    $targets = @('VulkanSceneRenderer', 'RendererLaunchOptions', 'ContainerCapture', 'container_version_consumer',
        'shader_interfaces', 'ReviewProjectValidator') + $googleTests
    $tests = $googleTests + @('review_handoff_cli_tests', 'shader_interfaces', 'shader_interface_mutations', 'shader_interface_evidence',
        'renderer_launch_description', 'renderer_launch_cli_tests',
        'renderer_lighting_cli_tests', 'render_queue_tests', 'container_version_consumer', 'sensor_capture_recipe_tests',
        'sensor_capture_batch_tests', 'installed_capture_api_cpu_regression', 'vulkan_diagnostics_tests',
        'windows_package_selected_dependencies_tests', 'windows_package_tinyusdz_tests',
        'candidate_qualification_tests', 'mixed_workflow_tests', 'windows_package_shaders_tests')
} else {
    if ($options.ENABLE_VIDEO_DECODER -ne 'ON' -or -not $VideoFixtures -or
        -not (Test-Path -LiteralPath (Join-Path $VideoFixtures 'manifest.json') -PathType Leaf)) {
        throw 'The media profile requires ENABLE_VIDEO_DECODER=ON and generated video fixtures.'
    }
    $googleTests = $tests = $targets = @('video_decoder_tests')
    $mediaCases = @(
        'H264ParameterSets.RedefinedSpsDoesNotChangeEarlierPpsBinding',
        'H264ParameterSets.PublishedSeedRemainsImmutableAfterParameterUpdate',
        'H264ParameterSets.OversizedSpsClearsOnlyItsDependentPps',
        'H264ParameterSets.HeaderlessIdrResolvesPreviouslySeenIdsAtBothLimits',
        'VideoDecoder.TimeBaseConvertsSignedPresentationTicks',
        'VideoDecoder.PresentsAllReorderedFramesAndDrainsAtEndInBothContainers',
        'VideoDecoder.SeeksToTheCoveringPtsAndPreservesTheFollowingFrame',
        'VideoDecoder.BadInputAndPreCancelledOperationsLeaveOtherReadersUsable',
        'VideoPlayback.SpeedChangesPreserveElapsedPresentationTime',
        'VideoPlayback.PausePreservesElapsedPresentationTime',
        'VideoPlayback.PlayStartsAtTheRequestedTimeWithinAFrame',
        'VideoPlayback.BackwardStepAfterBeforeStartSeekKeepsTheFirstOccurrence'
    )
    Copy-Item -LiteralPath (Join-Path $VideoFixtures 'manifest.json') -Destination $evidence
    Copy-Item -LiteralPath (Join-Path $build 'third_party_licenses/ffmpeg-runtime.json') -Destination $evidence
}

$inventory = [ordered]@{
    profile = $Profile
    revision = $revision
    configuration = $Configuration
    options = $options
    targets = $targets
    tests = $tests
    requiredMediaCases = $mediaCases
    gpuExecution = $false
}
$inventory | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $evidence 'profile.json') -Encoding utf8
cmake --build $build --config $Configuration --parallel $Parallel --target @targets 2>&1 |
    Tee-Object -FilePath (Join-Path $evidence 'build.log')
if ($LASTEXITCODE) { throw "Product build failed. See $evidence/build.log." }

if ($Profile -eq 'baseline') {
    python -B "$PSScriptRoot/check_product_artifacts.py" --build $build --config $Configuration `
        --expected-revision $revision --evidence "$evidence/artifacts.json"
    if ($LASTEXITCODE) { throw 'Final renderer or shader verification failed.' }
}

$oldFilter = $env:GTEST_FILTER
$oldFixtures = $env:CONTAINER_VIDEO_TEST_FIXTURES
$oldDecoder = $env:CONTAINER_VIDEO_DECODE
try {
    $env:GTEST_FILTER = '*'
    if ($Profile -eq 'media') {
        $env:GTEST_FILTER = $mediaCases -join ':'
        $env:CONTAINER_VIDEO_TEST_FIXTURES = (Resolve-Path -LiteralPath $VideoFixtures).Path
        $env:CONTAINER_VIDEO_DECODE = 'software'
    }
    $started = [DateTime]::UtcNow
    Invoke-RequiredCtests -Build $build -Configuration $Configuration -Evidence $evidence -Tests $tests
    if ($Profile -eq 'baseline') {
        $abi = Join-Path $build "shader-abi/$Configuration"
        $report = Get-Content -Raw -LiteralPath "$abi/coverage.json" -Encoding utf8
        $coverage = $report | ConvertFrom-Json
        $product = Get-Content -Raw -LiteralPath "$evidence/artifacts.json" | ConvertFrom-Json
        if ($coverage.status -ne 'passed' -or $coverage.configuration -ne $Configuration) {
            throw 'Missing shader interface qualification for this configuration.'
        }
        Copy-Item -LiteralPath "$abi/host.json", "$PSScriptRoot/shader_abi/inventory.json" -Destination $destination
        if ((Get-FileHash -LiteralPath "$destination/host.json").Hash -ne $coverage.hostSha256 -or
            (Get-FileHash -LiteralPath "$destination/inventory.json").Hash -ne $coverage.inventorySha256) {
            throw 'Shader interface evidence does not match the host or inventory.'
        }
        $contracts = Get-Content -Raw -LiteralPath "$destination/inventory.json" | ConvertFrom-Json
        $required = @($contracts.variants.PSObject.Properties.Name)
        $actual = @($coverage.variants.PSObject.Properties.Name)
        if (-not $required.Count -or (Compare-Object -CaseSensitive $required $actual)) {
            throw 'Shader interface coverage differs from the required inventory.'
        }
        foreach ($variant in $coverage.variants.PSObject.Properties) {
            $shader = @($product.shaders | Where-Object { $_.path -ceq "spv_shaders/$($variant.Name)" })
            if ($shader.Count -ne 1 -or $shader[0].sha256 -cne $variant.Value.evidence.spirvSha256) {
                throw "Shader interface evidence differs from the product for $($variant.Name)."
            }
        }
        [IO.File]::WriteAllText("$destination/coverage.json", $report)
    }
    foreach ($test in $googleTests) {
        $report = Get-Item -LiteralPath "$build/test_results/$test.xml"
        if ($report.LastWriteTimeUtc -lt $started) { throw "Stale GoogleTest report for $test." }
        Copy-Item -LiteralPath $report.FullName -Destination $evidence
        Assert-GoogleTestReport -Path $report.FullName -RequiredCases $mediaCases
    }
} finally {
    $env:GTEST_FILTER = $oldFilter
    $env:CONTAINER_VIDEO_TEST_FIXTURES = $oldFixtures
    $env:CONTAINER_VIDEO_DECODE = $oldDecoder
}
