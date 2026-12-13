# Exercise product selection without a renderer, GPU or complete release tree.
[CmdletBinding()]
param([Parameter(Mandatory = $true)][string]$TestWorkDirectory)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../../cmake/WindowsPackageShaders.ps1')
$build = Join-Path ([IO.Path]::GetFullPath($TestWorkDirectory)) ([guid]::NewGuid().ToString('N'))
$runtime = Join-Path $build 'Release'
$inventory = Join-Path $build 'product-artifacts/Release/inventory.txt'
$renderer = 'VulkanSceneRenderer.exe'
$first = 'spv_shaders/floor_plan.vert.spv'
$second = 'spv_shaders/floor_plan.frag.spv'
$header = [byte[]](@(3, 2, 35, 7) + [byte[]]::new(16))
New-Item -ItemType Directory -Path (Split-Path -Parent $inventory) -Force | Out-Null
foreach ($directory in @($build, $runtime)) {
    New-Item -ItemType Directory -Path (Join-Path $directory 'spv_shaders') -Force | Out-Null
    foreach ($relative in @($first, $second, 'spv_shaders/old_test.comp.spv', 'spv_shaders/stale.txt')) {
        [IO.File]::WriteAllBytes((Join-Path $directory $relative), $header)
    }
}

function Assert-Rejection([string[]]$Lines, [string]$Pattern) {
    if ($Lines) { [IO.File]::WriteAllLines($inventory, $Lines) }
    $failure = $null
    try { Read-ContainerPackageShaders $build $runtime @($first, $second) | Out-Null }
    catch { $failure = $_.Exception.Message }
    if (-not $failure -or $failure -notmatch $Pattern) {
        throw "Expected shader rejection '$Pattern', received '$failure'."
    }
}

Assert-Rejection @() 'Missing Release shader inventory'
Assert-Rejection @($renderer) 'Expected a Release renderer'
Assert-Rejection @("Debug/$renderer", $first, $second) 'Expected a Release renderer'
Assert-Rejection @($renderer, $first) 'Required shader'
Assert-Rejection @($renderer, $first, $second, 'spv_shaders/FLOOR_PLAN.vert.spv') 'Duplicate shader'
Assert-Rejection @($renderer, $first, $second, 'spv_shaders/missing.comp.spv') 'Missing configured shader'
foreach ($unexpected in @('spv_shaders/../floor_plan.vert.spv', 'other/extra.frag.spv', 'spv_shaders/stale.txt', '')) {
    Assert-Rejection @($renderer, $first, $second, $unexpected) 'Unexpected shader path'
}

foreach ($directory in @($build, $runtime)) {
    $exe = if ($directory -eq $build) { $renderer } else { "Release/$renderer" }
    [IO.File]::WriteAllLines($inventory, [string[]]@($exe, $first, $second))
    $hashes = Read-ContainerPackageShaders $build $directory @($first, $renderer)
    $stage = Join-Path $build $exe.Replace('/', '-')
    $copies = @(Copy-ContainerPackageShaders $directory $stage $hashes)
    $files = @(Get-ChildItem -LiteralPath (Join-Path $stage 'spv_shaders') -Force)
    if ($hashes.Count -ne 2 -or $copies.Count -ne 2 -or $files.Count -ne 2) {
        throw "Staged files differ from the product inventory: $files"
    }
    foreach ($relative in @($first, $second)) {
        if ((Get-FileHash -LiteralPath (Join-Path $stage $relative) -Algorithm SHA256).Hash -ne $hashes[$relative]) {
            throw "Incorrect staged shader: $relative"
        }
    }
}

[IO.File]::WriteAllBytes((Join-Path $runtime $first), [byte[]]::new(20))
Assert-Rejection @("Release/$renderer", $first, $second) 'Runtime shader differs'
[IO.File]::WriteAllBytes((Join-Path $build $first), [byte[]]::new(20))
Assert-Rejection @($renderer, $first, $second) 'Invalid SPIR-V'
Write-Output 'PASS Windows package shader inventory, staging and stale-output checks'
