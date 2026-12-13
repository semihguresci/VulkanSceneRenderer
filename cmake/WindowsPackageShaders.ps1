# Shaders.cmake writes one build-relative product inventory per configuration.
# The output directory also collects independently built tests and old variants.
function Read-ContainerPackageShaders {
    param([string]$BuildDirectory, [string]$RuntimeDirectory, [string[]]$RequiredFiles)

    $inventory = Join-Path $BuildDirectory 'product-artifacts/Release/inventory.txt'
    if (-not (Test-Path -LiteralPath $inventory -PathType Leaf)) {
        throw "Missing Release shader inventory: $inventory. Reconfigure and rebuild the renderer."
    }
    $lines = [IO.File]::ReadAllLines($inventory)
    if ($lines.Count -lt 2 -or $lines[0] -cnotin @('VulkanSceneRenderer.exe', 'Release/VulkanSceneRenderer.exe')) {
        throw "Expected a Release renderer and configured shaders in $inventory."
    }

    $hashes = @{}
    foreach ($relative in $lines[1..($lines.Count - 1)]) {
        # CMake selects stages and backend variants. Permit only flat SPIR-V paths.
        if ($relative -cnotmatch '\Aspv_shaders/[A-Za-z0-9_-]+(?:\.[A-Za-z0-9_-]+)*\.spv\z') {
            throw "Unexpected shader path '$relative' in $inventory."
        }
        if ($hashes.ContainsKey($relative)) { throw "Duplicate shader '$relative' in $inventory." }

        $built = Join-Path $BuildDirectory $relative
        $runtime = Join-Path $RuntimeDirectory $relative
        foreach ($file in @($built, $runtime)) {
            if (-not (Test-Path -LiteralPath $file -PathType Leaf)) { throw "Missing configured shader: $file" }
        }
        # Match the product validation's SPIR-V header and word-alignment check.
        $reader = [IO.BinaryReader]::new([IO.File]::OpenRead($built))
        try {
            if ($reader.BaseStream.Length -lt 20 -or $reader.BaseStream.Length % 4 -or
                $reader.ReadUInt32() -ne 0x07230203) {
                throw "Invalid SPIR-V file: $built"
            }
        } finally { $reader.Dispose() }
        $hashes[$relative] = (Get-FileHash -LiteralPath $built -Algorithm SHA256).Hash
        if ($runtime -ine $built -and (Get-FileHash -LiteralPath $runtime -Algorithm SHA256).Hash -ne $hashes[$relative]) {
            throw "Runtime shader differs from its configured build output: $runtime"
        }
    }
    foreach ($relative in $RequiredFiles) {
        if ($relative.StartsWith('spv_shaders/') -and $relative -cnotin $hashes.Keys) {
            throw "Required shader '$relative' is missing from $inventory."
        }
    }
    return $hashes
}

function Copy-ContainerPackageShaders {
    param([string]$RuntimeDirectory, [string]$StagingDirectory, [hashtable]$ShaderHashes)

    New-Item -ItemType Directory -Path (Join-Path $StagingDirectory 'spv_shaders') | Out-Null
    foreach ($relative in $ShaderHashes.Keys) {
        Copy-Item -LiteralPath (Join-Path $RuntimeDirectory $relative) -Destination (Join-Path $StagingDirectory $relative) -PassThru
    }
}
