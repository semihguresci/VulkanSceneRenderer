# The package reader always uses the catalog beside it. Exercise a private copy
# with independent fixture pins so no test can rewrite the release catalog.
[CmdletBinding()]
param([Parameter(Mandatory = $true)][string]$TestWorkDirectory)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$root = Join-Path ([IO.Path]::GetFullPath($TestWorkDirectory)) ([guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path (Join-Path $root 'notices') -Force | Out-Null
Copy-Item -LiteralPath (Join-Path $PSScriptRoot '../../cmake/SelectedDependencyPackage.ps1') -Destination $root
. (Join-Path $root 'SelectedDependencyPackage.ps1')
$catalogPath = Join-Path $root 'selected-dependency-catalog.json'
$supplement = Join-Path $root 'notices/fonts.txt'
$checks = 0

function New-TestSelection([string]$Name, [string]$NoticeHash) {
    return [ordered]@{
        name = $Name; version = '1.2.3'; role = 'runtime'; package = $Name; target = "${Name}::$Name"
        interfaceStatus = 'legacy-cpp-deprecated'; headerApiFamily = '0.8.*'; portVersionField = 'version'
        sourceRepository = "test/$Name"; sourceCommit = 'a' * 40; archiveType = 'zip'; archiveSha512 = 'b' * 128
        headerPolicy = 'raw'; headers = @(); notice = "$Name.txt"; noticePolicy = 'raw'; noticeSha256 = $NoticeHash
    }
}

# These SHA-256 values are pinned independently of the files written below.
$release = New-TestSelection 'fixture' '6a7e56e3744e9c71db555385bbcae906bb891af61ac5eb49784b843b0c223dfe'
$text = New-TestSelection 'snapshot' 'd6a42ed86a8a1aa165d9e7917bf647372cffd5c9960671cd4c86e329fc50e1ba'
$text.noticePolicy = 'lf'
$text.version = 'snapshot-' + $text.sourceCommit
$text.portVersionField = 'version-date'
$text.portVersion = '2025-01-15'
$text.interfaceStatus = 'snapshot'
$ui = New-TestSelection 'imgui' 'aa2ed0b4cb6ad21b8946c3c6477a01d47b81ed84910a71cd32e5f89f3879d3f1'
$ui.supplement = 'notices/fonts.txt'
$ui.supplementSha256 = '26b55192cb898b675adaa27bc54ee1e5091a63637f32c9e492289b08fb111234'
$ui.stagedSha256 = '9452f85153b5b023fbf287cf2a0ecb58362a12b7c907b8de23bff8966b4f2efd'
@{schema = 'container.selected-dependency-catalog'; version = 1; libraries = @($release, $text, $ui)} |
    ConvertTo-Json -Depth 16 | Set-Content -LiteralPath $catalogPath -Encoding UTF8

function Test-Index([string]$Name, [scriptblock]$Mutate, [string]$ErrorPattern = '') {
    $directory = Join-Path $root $Name
    $notices = (New-Item -ItemType Directory -Path (Join-Path $directory 'third_party_licenses') -Force).FullName
    [IO.File]::WriteAllText((Join-Path $notices 'fixture.txt'), "Independent release`n")
    [IO.File]::WriteAllText((Join-Path $notices 'snapshot.txt'), "Text`r`nnotice`r`n")
    [IO.File]::WriteAllText((Join-Path $notices 'imgui.txt'), "UI notice`n`nEmbedded fonts`n")
    [IO.File]::WriteAllText($supplement, "Embedded fonts`r`n")
    $rows = foreach ($entry in @($release, $text, $ui)) {
        $row = [ordered]@{}
        foreach ($key in $entry.Keys) {
            if ($key -ne 'headers') { $row[$key] = $entry[$key] }
        }
        if ($entry.name -ne 'snapshot') { $row.releaseVersion = '1.2.3' }
        $path = Join-Path $notices $entry.notice
        $row.sha256 = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
        $row
    }
    $document = @{
        schema = 'container.selected-dependencies'; version = 1; libraries = $rows
        catalogSha256 = (Get-FileHash -LiteralPath $catalogPath -Algorithm SHA256).Hash.ToLowerInvariant()
    }
    & $Mutate $document $notices
    if ($Name -ne 'missing-index') {
        $document | ConvertTo-Json -Depth 16 |
            Set-Content -LiteralPath (Join-Path $notices 'selected-dependencies.json') -Encoding UTF8
    }
    $failure = $null
    try { $actual = @(Read-ContainerSelectedDependencies -BuildDirectory $directory) }
    catch { $failure = $_.Exception.Message }
    if ($ErrorPattern) {
        if (-not $failure -or $failure -notmatch $ErrorPattern) {
            throw "Index case '$Name' expected '$ErrorPattern', received '$failure'."
        }
    } elseif ($failure -or $actual.Count -ne 3 -or $actual[0].interfaceStatus -cne 'legacy-cpp-deprecated' -or
              $actual[0].headerApiFamily -cne '0.8.*' -or $actual[0].releaseVersion -cne '1.2.3' -or
              $actual[1].PSObject.Properties['releaseVersion']) {
        throw "Index case '$Name' failed or lost provenance: $failure"
    }
    $script:checks++
}

Test-Index 'valid' {}
Test-Index 'missing-index' {} 'index is missing'
Test-Index 'stale-schema' { param($d) $d.version = 2 } 'stale selected dependency index'
Test-Index 'catalog-digest' { param($d) $d.catalogSha256 = 'e' * 64 } 'stale selected dependency index'
Test-Index 'stale-version' { param($d) $d.libraries[0].version = '9.9.9' } 'field version'
Test-Index 'stale-release' { param($d) $d.libraries[0].releaseVersion = '0.8.1' } 'field releaseVersion'
Test-Index 'wrong-api' { param($d) $d.libraries[0].headerApiFamily = '1.2.*' } 'field headerApiFamily'
Test-Index 'wrong-interface' { param($d) $d.libraries[0].interfaceStatus = 'current' } 'field interfaceStatus'
Test-Index 'wrong-commit' { param($d) $d.libraries[0].sourceCommit = 'c' * 40 } 'field sourceCommit'
Test-Index 'wrong-archive' { param($d) $d.libraries[0].archiveSha512 = 'c' * 128 } 'field archiveSha512'
Test-Index 'wrong-role' { param($d) $d.libraries[0].role = 'development' } 'field role'
Test-Index 'no-source' { param($d) $d.libraries[0].Remove('sourceRepository') } 'provenance fields'
Test-Index 'snapshot-release' { param($d) $d.libraries[1].releaseVersion = '2.0.0' } 'provenance fields'
Test-Index 'missing-library' { param($d) $d.libraries = $d.libraries[0..1] } 'wrong library count'
Test-Index 'duplicate-library' { param($d) $d.libraries[1].name = 'fixture' } 'duplicate selected dependency'
Test-Index 'duplicate-notice' { param($d) $d.libraries[1].notice = 'fixture.txt' } 'field notice'
Test-Index 'parent-path' { param($d) $d.libraries[0].notice = '../notice.txt' } 'field notice'
Test-Index 'backslash-path' { param($d) $d.libraries[0].notice = 'nested\notice.txt' } 'field notice'
Test-Index 'absolute-path' { param($d) $d.libraries[0].notice = 'C:\notice.txt' } 'field notice'
Test-Index 'missing-notice' { param($d, $n) Remove-Item -LiteralPath (Join-Path $n 'fixture.txt') } 'notice is missing or changed'
Test-Index 'changed-notice' {
    param($d, $n) [IO.File]::WriteAllText((Join-Path $n 'fixture.txt'), 'changed')
} 'notice is missing or changed'
Test-Index 'raw-crlf-rehashed' {
    param($d, $n)
    [IO.File]::WriteAllText((Join-Path $n 'fixture.txt'), "Independent release`r`n")
    $d.libraries[0].sha256 = 'c92aace2333f660b8708ec43b5249501c9be480df6ec92c9d0a89934cf781e77'
} 'authentic catalog hash'
Test-Index 'imgui-stale-no-font-notice' {
    param($d, $n)
    [IO.File]::WriteAllText((Join-Path $n 'imgui.txt'), "UI notice`n")
    $d.libraries[2].sha256 = $ui.noticeSha256
} 'staged notice or its supplement'
Test-Index 'changed-supplement' { [IO.File]::WriteAllText($supplement, 'Replacement') } 'embedded font attributions'
Test-Index 'wrong-hash' { param($d) $d.libraries[0].sha256 = '0' * 64 } 'notice is missing or changed'
Test-Index 'malformed-hash' { param($d) $d.libraries[0].sha256 = 'not-a-digest' } 'notice entry is invalid'
Write-Output "PASS $checks selected-dependency package index cases"
