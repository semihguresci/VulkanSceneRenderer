# Synthetic bytes exercise manifest validation only. This test never stages a release.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$TestWorkDirectory,
    [switch]$SkipJunctionTests
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../../cmake/FfmpegRedistributionPackage.ps1')
$root = Join-Path ([IO.Path]::GetFullPath($TestWorkDirectory)) ([guid]::NewGuid().ToString('N'))
$checks = 0

function Test-FfmpegBundle(
    [string]$Name,
    [string]$ExpectedError,
    [scriptblock]$Mutate = {},
    [scriptblock]$ChangeLayout = { param($bundle) $bundle }
) {
    $bundle = (New-Item -ItemType Directory -Path (Join-Path (Join-Path $root $Name) 'bundle') -Force).FullName
    $noticePath = Join-Path $bundle 'notice.txt'
    $sourcePath = Join-Path $bundle 'source.tar.gz'
    [IO.File]::WriteAllText($noticePath, 'synthetic notice bytes')
    [IO.File]::WriteAllText($sourcePath, 'synthetic source archive bytes')
    $selected = @(
        [pscustomobject]@{ file = 'avcodec-62.dll'; sha256 = 'a' * 64 }
        [pscustomobject]@{ file = 'avutil-60.dll'; sha256 = 'b' * 64 }
    )
    $document = [ordered]@{
        schema = 'container.ffmpeg-redistribution'
        version = 1
        provider = 'Synthetic test provider'
        build = 'test-build-full-detail'
        sourceUrl = 'https://example.invalid/archive'
        runtime = @(
            [ordered]@{ file = 'AVUTIL-60.DLL'; sha256 = 'B' * 64 }
            [ordered]@{ file = 'avcodec-62.dll'; sha256 = 'a' * 64 }
        )
        notices = @([ordered]@{ file = 'notice.txt'; sha256 = (Get-FileHash -LiteralPath $noticePath -Algorithm SHA256).Hash })
        sourceArchives = @([ordered]@{ file = 'source.tar.gz'; sha256 = (Get-FileHash -LiteralPath $sourcePath -Algorithm SHA256).Hash })
    }

    & $Mutate $document $bundle $selected
    $descriptorPath = Join-Path $bundle 'ffmpeg-redistribution.json'
    [IO.File]::WriteAllText($descriptorPath, ($document | ConvertTo-Json -Depth 10))
    $bundleInput = & $ChangeLayout $bundle $descriptorPath
    $failure = $null
    $actual = $null
    try { $actual = Read-ContainerFfmpegRedistribution -Directory $bundleInput -SelectedRuntime $selected }
    catch { $failure = $_.Exception.Message }
    if ($ExpectedError) {
        if ($failure -notlike "*$ExpectedError*") { throw "Bundle case '$Name' returned the wrong error: $failure" }
    } else {
        if ($failure) { throw "Bundle case '$Name' failed: $failure" }
        $descriptorHash = (Get-FileHash -LiteralPath $descriptorPath -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($actual.DescriptorPath -cne $descriptorPath -or $actual.DescriptorSha256 -cne $descriptorHash -or
            $actual.Provider -cne $document.provider -or $actual.Build -cne $document.build -or
            $actual.SourceUrl -cne $document['sourceUrl'] -or $actual.Runtime.Count -ne 2 -or
            $actual.Runtime[0].file -cne 'AVUTIL-60.DLL' -or $actual.Runtime[0].sha256 -cne ('b' * 64) -or
            $actual.Notices.Count -ne 1 -or $actual.Notices[0].path -cne $noticePath -or
            $actual.SourceArchives.Count -ne 1 -or $actual.SourceArchives[0].path -cne $sourcePath) {
            throw "Bundle case '$Name' returned invalid metadata."
        }
    }
    $script:checks++
}

Test-FfmpegBundle 'valid-reordered-runtime' ''
Test-FfmpegBundle 'valid-no-url' '' { param($doc) $doc.Remove('sourceUrl') }
Test-FfmpegBundle 'valid-date-like-build' '' { param($doc) $doc.build = '2026-01-03T00:00:00Z' }
Test-FfmpegBundle 'invalid-json' 'as UTF-8 JSON' -ChangeLayout {
    param($bundle, $manifest)
    [IO.File]::WriteAllText($manifest, '{')
    $bundle
}
Test-FfmpegBundle 'root-array' 'as UTF-8 JSON' -ChangeLayout {
    param($bundle, $manifest)
    [IO.File]::WriteAllText($manifest, "[$([IO.File]::ReadAllText($manifest))]")
    $bundle
}
Test-FfmpegBundle 'duplicate-provider-key' "Duplicate JSON field 'provider'" -ChangeLayout {
    param($bundle, $manifest)
    $text = [IO.File]::ReadAllText($manifest).Insert(1, '"provider": "ambiguous",')
    [IO.File]::WriteAllText($manifest, $text)
    $bundle
}
Test-FfmpegBundle 'duplicate-nested-escaped-key' "Duplicate JSON field 'file'" -ChangeLayout {
    param($bundle, $manifest)
    $original = [IO.File]::ReadAllText($manifest)
    $text = $original -creplace '"file"\s*:\s*"notice\.txt"', '"\u0066ile": "ambiguous.txt", "file": "notice.txt"'
    if ($text -ceq $original) { throw 'Could not insert a duplicate into the test manifest.' }
    [IO.File]::WriteAllText($manifest, $text)
    $bundle
}
Test-FfmpegBundle 'wrong-schema' 'version 1' { param($doc) $doc.schema = 'example.invalid' }
Test-FfmpegBundle 'string-version' 'version 1' { param($doc) $doc.version = '1' }
Test-FfmpegBundle 'wrong-version' 'version 1' { param($doc) $doc.version = 2 }
Test-FfmpegBundle 'blank-provider' 'nonblank string' { param($doc) $doc.provider = " `t" }
Test-FfmpegBundle 'unknown-field' 'Unknown FFmpeg redistribution manifest field' { param($doc) $doc.extra = $true }
Test-FfmpegBundle 'missing-build' "missing 'build'" { param($doc) $doc.Remove('build') }
Test-FfmpegBundle 'bad-url' 'absolute HTTP or HTTPS' { param($doc) $doc.sourceUrl = 'file:///local' }
Test-FfmpegBundle 'wrong-runtime-name' 'selected DLL name and SHA-256' { param($doc) $doc.runtime[0].file = 'wrong.dll' }
Test-FfmpegBundle 'wrong-runtime-digest' 'selected DLL name and SHA-256' { param($doc) $doc.runtime[0].sha256 = '1' * 64 }
Test-FfmpegBundle 'missing-runtime' 'exactly the selected FFmpeg DLLs' { param($doc) $doc.runtime = @($doc.runtime[0]) }
Test-FfmpegBundle 'extra-runtime' 'exactly the selected FFmpeg DLLs' {
    param($doc)
    $doc.runtime += [ordered]@{ file = 'foreign.dll'; sha256 = 'a' * 64 }
}
Test-FfmpegBundle 'duplicate-runtime' 'Duplicate FFmpeg redistribution file' {
    param($doc)
    $doc.runtime[1].file = 'avutil-60.dll'
}
Test-FfmpegBundle 'unreviewed-selected-runtime' 'selected DLL name and SHA-256' {
    param($doc, $bundle, $selected)
    $selected[0].sha256 = '1' * 64
}
Test-FfmpegBundle 'empty-notices' 'nonempty array' { param($doc) $doc.notices = @() }
Test-FfmpegBundle 'notice-object' 'nonempty array' { param($doc) $doc.notices = $doc.notices[0] }
Test-FfmpegBundle 'wrong-notice-row' 'must be a JSON object' { param($doc) $doc.notices = @('notice.txt') }
Test-FfmpegBundle 'wrong-notice-digest' 'SHA-256 does not match' { param($doc) $doc.notices[0].sha256 = '0' * 64 }
Test-FfmpegBundle 'malformed-notice-digest' 'SHA-256 is invalid' { param($doc) $doc.notices[0].sha256 = 'not-a-digest' }
Test-FfmpegBundle 'empty-source-archives' 'nonempty array' { param($doc) $doc.sourceArchives = @() }
Test-FfmpegBundle 'missing-source-archive' 'nonempty regular file' {
    param($doc, $bundle)
    Remove-Item -LiteralPath (Join-Path $bundle 'source.tar.gz')
}
Test-FfmpegBundle 'empty-source-archive-file' 'nonempty regular file' {
    param($doc, $bundle)
    [IO.File]::WriteAllText((Join-Path $bundle 'source.tar.gz'), '')
    $doc.sourceArchives[0].sha256 = 'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855'
}
Test-FfmpegBundle 'wrong-source-archive-digest' 'SHA-256 does not match' { param($doc) $doc.sourceArchives[0].sha256 = '0' * 64 }
Test-FfmpegBundle 'duplicate-evidence' 'Duplicate FFmpeg redistribution file' { param($doc) $doc.sourceArchives[0].file = 'NOTICE.txt' }
Test-FfmpegBundle 'duplicate-descriptor' 'Duplicate FFmpeg redistribution file' {
    param($doc)
    $doc.sourceArchives[0].file = 'FFMPEG-REDISTRIBUTION.json'
}
foreach ($test in @(
    @{ name = 'relative-path'; file = '..\source.tar.gz' }
    @{ name = 'absolute-path'; file = 'C:\source.tar.gz' }
    @{ name = 'nested-path'; file = 'nested/source.tar.gz' }
    @{ name = 'stream-path'; file = 'source.tar.gz:stream' }
    @{ name = 'trailing-dot'; file = 'source.tar.gz.' }
    @{ name = 'device-path'; file = 'NUL.tar.gz' }
)) {
    Test-FfmpegBundle $test.name 'safe Windows basename' { param($doc) $doc.sourceArchives[0].file = $test.file }
}
if ($SkipJunctionTests) {
    Write-Output 'SKIP three junction cases by request'
} else {
    Test-FfmpegBundle 'junction-directory' 'crosses a reparse point' -ChangeLayout {
        param($bundle)
        $link = Join-Path $root 'direct-junction'
        New-Item -ItemType Junction -Path $link -Target $bundle | Out-Null
        $link
    }
    Test-FfmpegBundle 'junction-ancestor' 'crosses a reparse point' -ChangeLayout {
        param($bundle)
        $link = Join-Path $root 'ancestor-junction'
        New-Item -ItemType Junction -Path $link -Target (Split-Path -Parent $bundle) | Out-Null
        Join-Path $link (Split-Path -Leaf $bundle)
    }
    Test-FfmpegBundle 'junction-evidence' 'nonempty regular file' -ChangeLayout {
        param($bundle)
        $source = Join-Path $bundle 'source.tar.gz'
        $external = (New-Item -ItemType Directory -Path (Join-Path $root 'external-evidence')).FullName
        Remove-Item -LiteralPath $source
        New-Item -ItemType Junction -Path $source -Target $external | Out-Null
        $bundle
    }
}

function Test-FfmpegStage(
    [string]$Name, [string]$ExpectedError, [scriptblock]$Mutate,
    [int]$ExpectedCount = 4, [bool]$VideoDecoderEnabled = $true
) {
    $stage = (New-Item -ItemType Directory -Path (Join-Path $root $Name) -Force).FullName
    $configured = @(foreach ($fileName in @('avcodec-62.dll', 'avformat-62.dll', 'AVUTIL-60.DLL', 'swscale-9.dll', 'swresample-6.dll')) {
        $path = Join-Path $stage $fileName
        [IO.File]::WriteAllText($path, "synthetic runtime bytes $fileName")
        [pscustomobject]@{ file = $fileName.ToLowerInvariant(); sha256 = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash }
    })
    [IO.File]::WriteAllText((Join-Path $stage 'unrelated.dll'), 'synthetic non-FFmpeg DLL')
    Remove-Item -LiteralPath (Join-Path $stage 'swresample-6.dll')
    & $Mutate $stage $configured
    if ($Name.StartsWith('media-disabled')) { $configured = @() }
    $failure = $null
    $actual = $null
    try { $actual = @(Confirm-ContainerFfmpegRuntime -Directory $stage -SelectedRuntime $configured -VideoDecoderEnabled $VideoDecoderEnabled) }
    catch { $failure = $_.Exception.Message }
    if ($ExpectedError) {
        if ($failure -notlike "*$ExpectedError*") { throw "Stage case '$Name' returned the wrong error: $failure" }
    } else {
        if ($failure) { throw "Stage case '$Name' failed: $failure" }
        if ($actual.Count -ne $ExpectedCount) { throw "Stage case '$Name' returned the wrong runtime count." }
        foreach ($row in $actual) {
            $expected = $configured | Where-Object file -ieq $row.file
            if ($row.sha256 -cne $expected.sha256.ToLowerInvariant()) {
                throw "Stage case '$Name' returned the wrong hash for '$($row.file)'."
            }
        }
    }
    $script:checks++
}

Test-FfmpegStage 'optional-runtime-absent' '' {}
Test-FfmpegStage 'optional-runtime-present' '' {
    param($stage)
    [IO.File]::WriteAllText((Join-Path $stage 'swresample-6.dll'), 'synthetic runtime bytes swresample-6.dll')
} -ExpectedCount 5
Test-FfmpegStage 'required-runtime-missing' "missing the required FFmpeg 'avutil'" {
    param($stage)
    Remove-Item -LiteralPath (Join-Path $stage 'AVUTIL-60.DLL')
}
Test-FfmpegStage 'decoder-runtime-missing' "missing the required FFmpeg 'swscale'" {
    param($stage)
    Remove-Item -LiteralPath (Join-Path $stage 'swscale-9.dll')
}
Test-FfmpegStage 'encoder-optional-swscale-absent' '' {
    param($stage)
    Remove-Item -LiteralPath (Join-Path $stage 'swscale-9.dll')
} -ExpectedCount 3 -VideoDecoderEnabled $false
Test-FfmpegStage 'encoder-optional-swscale-present' '' {} -VideoDecoderEnabled $false
Test-FfmpegStage 'runtime-tampered' 'SHA-256 does not match' {
    param($stage)
    [IO.File]::AppendAllText((Join-Path $stage 'avcodec-62.dll'), 'changed')
}
Test-FfmpegStage 'unexpected-ffmpeg-dll' 'absent from the configured redistribution inventory' {
    param($stage)
    [IO.File]::WriteAllText((Join-Path $stage 'avfilter-11.dll'), 'synthetic unrelated FFmpeg DLL')
}
Test-FfmpegStage 'media-disabled-unexpected-dll' 'absent from the configured redistribution inventory' {} -VideoDecoderEnabled $false
Test-FfmpegStage 'media-disabled-empty-stage' '' {
    param($stage)
    foreach ($name in @('avcodec-62.dll', 'avformat-62.dll', 'AVUTIL-60.DLL', 'swscale-9.dll')) {
        Remove-Item -LiteralPath (Join-Path $stage $name)
    }
} -ExpectedCount 0 -VideoDecoderEnabled $false
Write-Output "PASS $checks FFmpeg redistribution package cases"
