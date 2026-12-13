function Get-ContainerSelectedCatalogHash {
    $path = Join-Path $PSScriptRoot 'selected-dependency-catalog.json'
    return (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
}

function Get-ContainerNoticeTextHash([string]$Text) {
    $algorithm = [Security.Cryptography.SHA256]::Create()
    try {
        $digest = $algorithm.ComputeHash([Text.Encoding]::UTF8.GetBytes($Text))
        return [BitConverter]::ToString($digest).Replace('-', '').ToLowerInvariant()
    } finally {
        $algorithm.Dispose()
    }
}

function Read-ContainerSelectedDependencies {
    param([Parameter(Mandatory = $true)][string]$BuildDirectory)

    $noticeDirectory = Join-Path $BuildDirectory 'third_party_licenses'
    $indexPath = Join-Path $noticeDirectory 'selected-dependencies.json'
    if (-not (Test-Path -LiteralPath $indexPath -PathType Leaf)) {
        throw 'The selected dependency notice index is missing. Reconfigure the build.'
    }
    $catalogPath = Join-Path $PSScriptRoot 'selected-dependency-catalog.json'
    $catalog = Get-Content -LiteralPath $catalogPath -Raw -Encoding UTF8 | ConvertFrom-Json
    $index = Get-Content -LiteralPath $indexPath -Raw -Encoding UTF8 | ConvertFrom-Json
    if ($catalog.schema -cne 'container.selected-dependency-catalog' -or
        ($catalog.version -isnot [int] -and $catalog.version -isnot [long]) -or $catalog.version -ne 1 -or
        $catalog.libraries -isnot [array] -or $catalog.libraries.Count -eq 0) {
        throw "Invalid selected dependency catalog: $catalogPath"
    }
    if ($index.schema -cne 'container.selected-dependencies' -or
        ($index.version -isnot [int] -and $index.version -isnot [long]) -or $index.version -ne 1 -or
        $index.libraries -isnot [array] -or $index.catalogSha256 -isnot [string] -or
        $index.catalogSha256 -cne (Get-ContainerSelectedCatalogHash)) {
        throw "Invalid or stale selected dependency index: $indexPath. Reconfigure with $catalogPath."
    }
    $expected = @{}
    foreach ($entry in $catalog.libraries) {
        if ($entry.name -isnot [string] -or $entry.name -cnotmatch '\A[a-z0-9-]+\z' -or
            $expected.ContainsKey($entry.name) -or $entry.role -cne 'runtime' -or
            $entry.noticePolicy -cnotin @('raw', 'lf') -or $entry.noticeSha256 -cnotmatch '\A[0-9a-f]{64}\z') {
            throw "Invalid or duplicate selected runtime dependency in ${catalogPath}: $($entry.name)"
        }
        $expected[$entry.name] = $entry
    }
    if ($index.libraries.Count -ne $expected.Count) {
        throw 'The selected dependency notice index has the wrong library count.'
    }

    # Decode strictly and retain the BOM if present. The LF policy changes CRLF only.
    $utf8 = [Text.UTF8Encoding]::new($false, $true)
    $filenames = @{}
    foreach ($library in $index.libraries) {
        $name = $library.name
        if ($name -isnot [string] -or -not $expected.ContainsKey($name)) {
            throw "Unknown or duplicate selected dependency: $name"
        }
        $entry = $expected[$name]
        $expected.Remove($name)

        # Header pins are checked at configure time. Every other catalog field
        # must survive the merged inventory and the Windows package manifest.
        $fields = @($entry.PSObject.Properties.Name | Where-Object { $_ -cne 'headers' })
        if ($entry.version -cnotlike 'snapshot-*') {
            $fields += 'releaseVersion'
        }
        $actual = @($library.PSObject.Properties.Name)
        if ($actual.Count -ne $fields.Count + 1 -or $actual -cnotcontains 'sha256') {
            throw "Unexpected provenance fields for selected dependency: $name"
        }
        foreach ($field in $fields) {
            $value = if ($field -ceq 'releaseVersion') { $entry.version } else { $entry.$field }
            if ($actual -cnotcontains $field -or $library.$field -isnot [string] -or $library.$field -cne $value) {
                throw "Selected dependency $name field $field in $indexPath differs from $catalogPath (expected '$value')."
            }
        }
        $filename = $library.notice
        if ($filename -cnotmatch '\A[A-Za-z0-9_.-]+\z' -or $filename -in @('.', '..') -or
            $filenames.ContainsKey($filename) -or $library.sha256 -isnot [string] -or
            $library.sha256 -cnotmatch '\A[0-9a-f]{64}\z') {
            throw "The selected dependency notice entry is invalid: $name"
        }
        $filenames[$filename] = $true
        $noticePath = Join-Path $noticeDirectory $filename
        if (-not (Test-Path -LiteralPath $noticePath -PathType Leaf) -or
            ((Get-Item -LiteralPath $noticePath).Attributes -band [IO.FileAttributes]::ReparsePoint) -or
            (Get-FileHash -LiteralPath $noticePath -Algorithm SHA256).Hash.ToLowerInvariant() -cne $library.sha256) {
            throw "The selected dependency notice is missing or changed: $name"
        }

        # The inventory records the actual staged bytes, even for an upstream
        # notice authenticated with line-ending normalization.
        $upstreamHash = $library.sha256
        if ($entry.PSObject.Properties['supplement']) {
            if ($entry.supplement -cnotmatch '\Anotices/[a-zA-Z0-9_.-]+\.txt\z' -or
                $entry.stagedSha256 -cne $library.sha256) {
                throw "The staged notice or its supplement differs from the catalog: $name"
            }
            $source = Join-Path $PSScriptRoot $entry.supplement
            $supplement = $utf8.GetString([IO.File]::ReadAllBytes($source)).Replace("`r`n", "`n")
            $staged = $utf8.GetString([IO.File]::ReadAllBytes($noticePath))
            if (-not $supplement -or (Get-ContainerNoticeTextHash $supplement) -cne $entry.supplementSha256 -or
                -not $staged.EndsWith("`n$supplement", [StringComparison]::Ordinal)) {
                throw "The selected notice lacks its authentic embedded font attributions: $name"
            }
            $upstreamHash = Get-ContainerNoticeTextHash $staged.Substring(0, $staged.Length - $supplement.Length - 1)
        } elseif ($entry.noticePolicy -ceq 'lf') {
            $upstreamHash = Get-ContainerNoticeTextHash $utf8.GetString([IO.File]::ReadAllBytes($noticePath)).Replace("`r`n", "`n")
        }
        if ($upstreamHash -cne $entry.noticeSha256) {
            throw "The selected dependency notice differs from the authentic catalog hash: $name"
        }
    }
    return $index.libraries
}
