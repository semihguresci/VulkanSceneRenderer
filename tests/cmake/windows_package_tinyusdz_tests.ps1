# Exercise package preflight with sentinel files and without staging a release.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$TestWorkDirectory
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$packageScript = (Resolve-Path (Join-Path $PSScriptRoot '../../cmake/package_windows.ps1')).Path
$workDirectory = Join-Path ([IO.Path]::GetFullPath($TestWorkDirectory)) ([guid]::NewGuid().ToString('N'))
$runtimeDirectory = Join-Path $workDirectory 'runtime'
$dependencyDirectory = Join-Path $workDirectory 'dependencies'
$outputDirectory = Join-Path $workDirectory 'must-not-stage'
New-Item -ItemType Directory -Path @($runtimeDirectory,
    (Join-Path $dependencyDirectory 'x64-windows/share')) -Force | Out-Null
$caseCount = 0

function Assert-Preflight([string[]]$CacheLines, [string]$ExpectedError, [switch]$InvalidSource) {
    $CacheLines | Set-Content -LiteralPath (Join-Path $workDirectory 'CMakeCache.txt') -Encoding UTF8
    $arguments = @{
        Version = '0.0.0-test'
        RuntimeDirectory = $runtimeDirectory
        VcpkgInstalledDirectory = $dependencyDirectory
        BuildDirectory = $workDirectory
        OutputDirectory = $outputDirectory
    }
    if ($InvalidSource) {
        $arguments.TinyUsdzSourceDirectory = Join-Path $workDirectory 'missing-tinyusdz-source'
    }
    $failure = $null
    try { & $packageScript @arguments | Out-Null } catch { $failure = $_.Exception.Message }
    if ($failure -ne $ExpectedError) {
        throw "Expected '$ExpectedError', received '$failure'. Cache: $($CacheLines -join ', ')"
    }
    if (Test-Path -LiteralPath $outputDirectory) {
        throw 'A preflight rejection must not create staging or archive output.'
    }
    $script:caseCount++
}

$missingOption = 'The build does not record ENABLE_TINYUSDZ_USD_LOADER. Reconfigure and rebuild before packaging.'
Assert-Preflight @('# no TinyUSDZ option') $missingOption
Assert-Preflight @('ENABLE_TINYUSDZ_USD_LOADER:BOOL=OFF',
    'ENABLE_TINYUSDZ_USD_LOADER:BOOL=ON') $missingOption

# Reaching the next mandatory cache check proves TinyUSDZ's disabled path did
# not prompt for, resolve, or read a source directory. Invalid stale paths are
# harmless too, and all CMake false constants have the same behavior.
$nextOption = 'The build does not record ENABLE_PHYSICS. Reconfigure and rebuild before packaging.'
foreach ($value in @('', '0', 'OFF', 'No', 'false', 'N', 'IGNORE', 'NOTFOUND', 'source-NOTFOUND')) {
    Assert-Preflight @("ENABLE_TINYUSDZ_USD_LOADER:BOOL=$value") $nextOption
}
Assert-Preflight @('ENABLE_TINYUSDZ_USD_LOADER:BOOL=OFF') $nextOption -InvalidSource

$enabledError = 'The TinyUSDZ-enabled build requires -TinyUsdzSourceDirectory for its upstream and bundled notices.'
foreach ($value in @('ON', 'Y', '2')) {
    Assert-Preflight @("ENABLE_TINYUSDZ_USD_LOADER:BOOL=$value") $enabledError
}

$minimalCache = @('ENABLE_TINYUSDZ_USD_LOADER:BOOL=OFF', 'ENABLE_PHYSICS:BOOL=OFF')
$shaderDirectory = Join-Path $runtimeDirectory 'spv_shaders'
New-Item -ItemType Directory -Path $shaderDirectory | Out-Null

& {
    # Exercise the runtime-file gate independently of the checkout's state.
    function git {
        $global:LASTEXITCODE = 0
        switch ($args -join ' ') {
            'rev-parse HEAD' { '0000000000000000000000000000000000000000' }
            'status --porcelain' { }
            default { throw "Unexpected git invocation: $args" }
        }
    }

    Assert-Preflight $minimalCache 'Missing runtime file: VulkanSceneRenderer.exe'

    $buildRenderer = Join-Path $workDirectory 'VulkanSceneRenderer.exe'
    $runtimeRenderer = Join-Path $runtimeDirectory 'VulkanSceneRenderer.exe'
    Set-Content -LiteralPath $buildRenderer -Value 'Release renderer bytes for preflight only' -Encoding ASCII
    Copy-Item -LiteralPath $buildRenderer -Destination $runtimeRenderer
    $identityPath = Join-Path $workDirectory 'release_identity/Release/renderer.json'
    $rebuild = 'Rebuild the Release renderer before packaging.'
    Assert-Preflight $minimalCache "Missing Release renderer build identity at '$identityPath'. $rebuild"

    New-Item -ItemType Directory -Path (Split-Path -Parent $identityPath) -Force | Out-Null
    Set-Content -LiteralPath $identityPath -Value '{' -Encoding ASCII
    Assert-Preflight $minimalCache "Invalid renderer build identity at '$identityPath'. $rebuild"

    $head = '0000000000000000000000000000000000000000'
    $other = 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa'
    $identity = [ordered]@{
        schema = 'container.windows-renderer-build-identity'
        version = 1
        configuration = 'Release'
        revision = $head
        sha256 = (Get-FileHash -LiteralPath $buildRenderer -Algorithm SHA256).Hash.ToLowerInvariant()
    }

    foreach ($revision in @($other, "$head-dirty")) {
        $identity.revision = $revision
        $identity | ConvertTo-Json | Set-Content -LiteralPath $identityPath -Encoding UTF8
        Assert-Preflight $minimalCache "Renderer build revision '$revision' does not match the clean checkout '$head'. $rebuild"
    }
    $identity.revision = $head
    $identity.configuration = 'Debug'
    $identity | ConvertTo-Json | Set-Content -LiteralPath $identityPath -Encoding UTF8
    Assert-Preflight $minimalCache "The renderer build identity records 'Debug' instead of 'Release'. $rebuild"

    $identity.configuration = 'Release'
    $catalogError = "The renderer build identity does not match the selected dependency catalog. $rebuild"
    $identity | ConvertTo-Json | Set-Content -LiteralPath $identityPath -Encoding UTF8
    Assert-Preflight $minimalCache $catalogError
    $identity.catalogSha256 = 'f' * 64
    $identity | ConvertTo-Json | Set-Content -LiteralPath $identityPath -Encoding UTF8
    Assert-Preflight $minimalCache $catalogError
    $catalogPath = Join-Path $PSScriptRoot '../../cmake/selected-dependency-catalog.json'
    $identity.catalogSha256 = (Get-FileHash -LiteralPath $catalogPath -Algorithm SHA256).Hash.ToLowerInvariant()
    $identity | ConvertTo-Json | Set-Content -LiteralPath $identityPath -Encoding UTF8
    Set-Content -LiteralPath $runtimeRenderer -Value 'Unrelated renderer bytes for preflight only' -Encoding ASCII
    Assert-Preflight $minimalCache 'The renderer executable does not match the Release build identity. Use the rebuilt executable from the selected build or refresh the separately staged runtime.'
    Copy-Item -LiteralPath $buildRenderer -Destination $runtimeRenderer

    Assert-Preflight $minimalCache 'Missing runtime file: ContainerCapture.exe'

    $buildCaptureCli = Join-Path $workDirectory 'ContainerCapture.exe'
    $runtimeCaptureCli = Join-Path $runtimeDirectory 'ContainerCapture.exe'
    Set-Content -LiteralPath $buildCaptureCli -Value 'Release capture CLI bytes for preflight only' -Encoding ASCII
    Copy-Item -LiteralPath $buildCaptureCli -Destination $runtimeCaptureCli
    $captureIdentityPath = Join-Path $workDirectory 'release_identity/Release/capture-cli.json'
    $rebuildCapture = 'Rebuild the Release capture CLI before packaging.'
    Assert-Preflight $minimalCache "Missing Release capture CLI build identity at '$captureIdentityPath'. $rebuildCapture"

    Set-Content -LiteralPath $captureIdentityPath -Value '{' -Encoding ASCII
    Assert-Preflight $minimalCache "Invalid capture CLI build identity at '$captureIdentityPath'. $rebuildCapture"
    Copy-Item -LiteralPath $identityPath -Destination $captureIdentityPath
    Assert-Preflight $minimalCache "Invalid capture CLI build identity at '$captureIdentityPath'. $rebuildCapture"

    $captureIdentity = [ordered]@{
        schema = 'container.windows-capture-cli-build-identity'
        version = 1
        configuration = 'Release'
        revision = $head
        sha256 = (Get-FileHash -LiteralPath $buildCaptureCli -Algorithm SHA256).Hash.ToLowerInvariant()
    }

    foreach ($revision in @($other, "$head-dirty")) {
        $captureIdentity.revision = $revision
        $captureIdentity | ConvertTo-Json | Set-Content -LiteralPath $captureIdentityPath -Encoding UTF8
        Assert-Preflight $minimalCache "Capture CLI build revision '$revision' does not match the clean checkout '$head'. $rebuildCapture"
    }
    $captureIdentity.revision = $head
    $captureIdentity.configuration = 'Debug'
    $captureIdentity | ConvertTo-Json | Set-Content -LiteralPath $captureIdentityPath -Encoding UTF8
    Assert-Preflight $minimalCache "The capture CLI build identity records 'Debug' instead of 'Release'. $rebuildCapture"

    $captureIdentity.configuration = 'Release'
    $captureIdentity | ConvertTo-Json | Set-Content -LiteralPath $captureIdentityPath -Encoding UTF8
    Set-Content -LiteralPath $runtimeCaptureCli -Value 'Earlier Release capture CLI bytes for preflight only' -Encoding ASCII
    Assert-Preflight $minimalCache 'The capture CLI executable does not match the Release build identity. Use the rebuilt executable from the selected build or refresh the separately staged runtime.'
    Copy-Item -LiteralPath $buildCaptureCli -Destination $runtimeCaptureCli

    # Byte-identical relocated executables reach the remaining runtime checks.
    foreach ($shader in @('brdf_lut.comp.spv', 'equirect_to_cubemap.comp.spv',
            'irradiance_convolution.comp.spv', 'prefilter_specular.comp.spv')) {
        Assert-Preflight $minimalCache "Missing runtime file: spv_shaders/$shader"
        # These files are sentinels. The preflight never loads shader binaries.
        New-Item -ItemType File -Path (Join-Path $shaderDirectory $shader) | Out-Null
    }
    Assert-Preflight $minimalCache 'Missing runtime file: BimRoboticsTwin.exe'
}

"PASS $caseCount Windows packaging preflight cases"
