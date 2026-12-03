function Assert-ContainerFfmpegUniqueJsonFields {
    param([byte[]]$Bytes)

    # The framework exposes JSON property names as elements, including escaped
    # names, without merging duplicates the way ConvertFrom-Json does.
    if ($PSVersionTable.PSEdition -eq 'Desktop') {
        Add-Type -AssemblyName System.Runtime.Serialization -ErrorAction Stop
    }
    $quotas = [Xml.XmlDictionaryReaderQuotas]::new()
    $quotas.MaxDepth = 16
    $quotas.MaxStringContentLength = 1MB
    $reader = [System.Runtime.Serialization.Json.JsonReaderWriterFactory]::CreateJsonReader($Bytes, $quotas)
    $objectFields = @{}
    try {
        while ($reader.Read()) {
            $depth = $reader.Depth
            if ($reader.NodeType -eq [Xml.XmlNodeType]::Element) {
                if ($objectFields.ContainsKey($depth - 1)) {
                    $name = if ($reader.NamespaceURI -eq 'item') { $reader.GetAttribute('item') } else { $reader.LocalName }
                    if (-not $objectFields[$depth - 1].Add($name)) {
                        throw "Duplicate JSON field '$name'."
                    }
                }
                if ($reader.GetAttribute('type') -eq 'object' -and -not $reader.IsEmptyElement) {
                    $objectFields[$depth] = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
                }
            } elseif ($reader.NodeType -eq [Xml.XmlNodeType]::EndElement) {
                $objectFields.Remove($depth)
            }
        }
    } finally {
        $reader.Dispose()
    }
}

function Assert-ContainerFfmpegFields {
    param([object]$Value, [string[]]$Required, [string[]]$Optional = @(), [string]$Context)

    if ($Value -isnot [PSCustomObject]) {
        throw "The FFmpeg redistribution $Context must be a JSON object."
    }
    $names = @($Value.PSObject.Properties.Name)
    foreach ($name in $Required) {
        if ($name -cnotin $names) { throw "The FFmpeg redistribution $Context is missing '$name'." }
    }
    foreach ($name in $names) {
        if ($name -cnotin $Required -and $name -cnotin $Optional) {
            throw "Unknown FFmpeg redistribution $Context field '$name'."
        }
    }
}

function ConvertTo-ContainerFfmpegFileRow {
    param([object]$Value, [string]$Context)

    if ($Value.file -isnot [string] -or $Value.file -cnotmatch '\A[A-Za-z0-9][A-Za-z0-9._+-]{0,127}\z' -or
        $Value.file.EndsWith('.') -or $Value.file -match '\A(?:CON|PRN|AUX|NUL|COM[0-9]|LPT[0-9])(?:\.|\z)') {
        throw "The FFmpeg redistribution $Context file must be a safe Windows basename."
    }
    if ($Value.sha256 -isnot [string] -or $Value.sha256 -cnotmatch '\A[0-9a-fA-F]{64}\z') {
        throw "The FFmpeg redistribution $Context SHA-256 is invalid for '$($Value.file)'."
    }
    [pscustomobject]@{ file = $Value.file; sha256 = $Value.sha256.ToLowerInvariant() }
}

function Get-ContainerFfmpegBundleFile {
    param([IO.DirectoryInfo]$Directory, [string]$Name)

    $item = Get-Item -LiteralPath (Join-Path $Directory.FullName $Name) -Force -ErrorAction SilentlyContinue
    if ($item -isnot [IO.FileInfo] -or $item.Name -ine $Name -or $item.DirectoryName -ine $Directory.FullName -or
        ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -or $item.Length -eq 0) {
        throw "The FFmpeg redistribution bundle requires a nonempty regular file '$Name' directly in its directory."
    }
    $item
}

function Get-ContainerFfmpegRuntimeFamily {
    param([string]$FileName)

    if ($FileName.ToLowerInvariant() -cmatch '\A(avcodec|avdevice|avfilter|avformat|avutil|swresample|swscale|postproc)-[0-9]+\.dll\z') {
        return $Matches[1]
    }
}

function Get-ContainerFfmpegRuntimeIndex {
    param([object[]]$SelectedRuntime)

    $selected = [Collections.Generic.Dictionary[string,string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($runtime in $SelectedRuntime) {
        $row = ConvertTo-ContainerFfmpegFileRow -Value $runtime -Context 'selected runtime'
        if (-not (Get-ContainerFfmpegRuntimeFamily -FileName $row.file) -or $selected.ContainsKey($row.file)) {
            throw "Invalid or duplicate FFmpeg selected runtime DLL '$($row.file)'."
        }
        $selected.Add($row.file, $row.sha256)
    }
    $selected
}

# Verify the publisher's evidence against the exact runtime chosen by packaging.
# The manifest records the publisher's attestation. Hash verification establishes
# file identity; completeness and rights still require publisher review.
function Read-ContainerFfmpegRedistribution {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$Directory,
        [Parameter(Mandatory = $true)][object[]]$SelectedRuntime
    )

    $bundle = Get-Item -LiteralPath $Directory -Force -ErrorAction Stop
    if ($bundle -isnot [IO.DirectoryInfo]) {
        throw 'The FFmpeg redistribution bundle path must name a directory.'
    }
    for ($ancestor = $bundle; $null -ne $ancestor; $ancestor = $ancestor.Parent) {
        if ($ancestor.Attributes -band [IO.FileAttributes]::ReparsePoint) {
            throw "The FFmpeg redistribution bundle path crosses a reparse point '$($ancestor.FullName)'."
        }
    }

    $descriptor = Get-ContainerFfmpegBundleFile -Directory $bundle -Name 'ffmpeg-redistribution.json'
    if ($descriptor.Length -gt 1MB) { throw 'The FFmpeg redistribution manifest exceeds 1 MiB.' }
    $descriptorBytes = [IO.File]::ReadAllBytes($descriptor.FullName)
    $sha256 = [Security.Cryptography.SHA256]::Create()
    try {
        $descriptorHash = [BitConverter]::ToString($sha256.ComputeHash($descriptorBytes)).Replace('-', '').ToLowerInvariant()
        $utf8 = [Text.UTF8Encoding]::new($false, $true)
        $json = $utf8.GetString($descriptorBytes).TrimStart([char]0xFEFF)
        if (-not $json.TrimStart().StartsWith('{')) { throw 'Expected a JSON object.' }
        Assert-ContainerFfmpegUniqueJsonFields -Bytes $descriptorBytes
        $jsonArguments = @{ InputObject = $json; ErrorAction = 'Stop' }
        if ((Get-Command ConvertFrom-Json).Parameters.ContainsKey('DateKind')) { $jsonArguments.DateKind = 'String' }
        $document = ConvertFrom-Json @jsonArguments
    } catch {
        throw "Cannot read the FFmpeg redistribution manifest as UTF-8 JSON. $($_.Exception.Message)"
    } finally {
        $sha256.Dispose()
    }

    Assert-ContainerFfmpegFields -Value $document -Required @('schema', 'version', 'provider', 'build', 'runtime', 'notices', 'sourceArchives') `
        -Optional @('sourceUrl') -Context 'manifest'
    if ($document.schema -isnot [string] -or $document.schema -cne 'container.ffmpeg-redistribution' -or
        ($document.version -isnot [int] -and $document.version -isnot [long]) -or $document.version -ne 1) {
        throw 'The FFmpeg redistribution manifest must use container.ffmpeg-redistribution version 1.'
    }
    foreach ($field in @('provider', 'build')) {
        $value = $document.PSObject.Properties[$field].Value
        if ($value -isnot [string] -or [string]::IsNullOrWhiteSpace($value)) {
            throw "The FFmpeg redistribution manifest field '$field' must be a nonblank string."
        }
    }
    $sourceUrl = $null
    if ($document.PSObject.Properties['sourceUrl']) {
        $sourceUrl = $document.sourceUrl
        $uri = $null
        if ($sourceUrl -isnot [string] -or -not [uri]::TryCreate($sourceUrl, [UriKind]::Absolute, [ref]$uri) -or
            $uri.Scheme -notin @('http', 'https') -or -not $uri.Host -or $uri.UserInfo) {
            throw 'The optional FFmpeg redistribution sourceUrl must be an absolute HTTP or HTTPS URL without user info.'
        }
    }

    $selected = Get-ContainerFfmpegRuntimeIndex -SelectedRuntime $SelectedRuntime
    $files = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    [void]$files.Add($descriptor.Name)
    $validated = @{}
    foreach ($section in @('runtime', 'notices', 'sourceArchives')) {
        $rows = $document.PSObject.Properties[$section].Value
        if ($rows -isnot [array] -or $rows.Count -eq 0) {
            throw "The FFmpeg redistribution '$section' must be a nonempty array."
        }
        if ($section -eq 'runtime' -and $rows.Count -ne $selected.Count) {
            throw 'The FFmpeg redistribution manifest runtime must list exactly the selected FFmpeg DLLs.'
        }
        $validated[$section] = @(foreach ($value in $rows) {
            Assert-ContainerFfmpegFields -Value $value -Required @('file', 'sha256') -Context $section
            $row = ConvertTo-ContainerFfmpegFileRow -Value $value -Context $section
            if (-not $files.Add($row.file)) {
                throw "Duplicate FFmpeg redistribution file '$($row.file)'."
            }
            if ($section -eq 'runtime') {
                if (-not $selected.ContainsKey($row.file) -or $selected[$row.file] -cne $row.sha256) {
                    throw "FFmpeg redistribution runtime '$($row.file)' does not match the selected DLL name and SHA-256."
                }
                $row
            } else {
                $file = Get-ContainerFfmpegBundleFile -Directory $bundle -Name $row.file
                $actualHash = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256 -ErrorAction Stop).Hash
                if ($actualHash -ine $row.sha256) {
                    throw "The FFmpeg redistribution $section file '$($row.file)' SHA-256 does not match its manifest."
                }
                [pscustomobject]@{ file = $row.file; sha256 = $row.sha256; path = $file.FullName }
            }
        })
    }
    [pscustomobject]@{
        DescriptorPath = $descriptor.FullName
        DescriptorSha256 = $descriptorHash
        Provider = $document.provider
        Build = $document.build
        SourceUrl = $sourceUrl
        Runtime = $validated.runtime
        Notices = $validated.notices
        SourceArchives = $validated.sourceArchives
    }
}

# The PE staging step places runtime DLLs alongside the application executables.
# Require each staged FFmpeg DLL to match the configured inventory. Decoding also
# imports swscale for RGBA conversion; the encoder can use its own conversion.
function Confirm-ContainerFfmpegRuntime {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$Directory,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][object[]]$SelectedRuntime,
        [Parameter(Mandatory = $true)][bool]$VideoDecoderEnabled
    )

    $stage = Get-Item -LiteralPath $Directory -Force -ErrorAction Stop
    if ($stage -isnot [IO.DirectoryInfo] -or ($stage.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw 'The Windows package runtime stage must be a regular directory.'
    }
    $selected = Get-ContainerFfmpegRuntimeIndex -SelectedRuntime $SelectedRuntime
    $families = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    $actual = @(foreach ($entry in (Get-ChildItem -LiteralPath $stage.FullName -Force -ErrorAction Stop | Sort-Object Name)) {
        $family = Get-ContainerFfmpegRuntimeFamily -FileName $entry.Name
        if (-not $family) { continue }
        if (-not $selected.ContainsKey($entry.Name)) {
            throw "The staged FFmpeg runtime DLL '$($entry.Name)' is absent from the configured redistribution inventory."
        }
        $file = Get-ContainerFfmpegBundleFile -Directory $stage -Name $entry.Name
        $hash = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256 -ErrorAction Stop).Hash.ToLowerInvariant()
        if ($selected[$entry.Name] -cne $hash) {
            throw "The staged FFmpeg runtime DLL '$($entry.Name)' SHA-256 does not match the configured inventory."
        }
        [void]$families.Add($family)
        [pscustomobject]@{ file = $entry.Name; sha256 = $hash }
    })
    if ($selected.Count -gt 0) {
        $requiredFamilies = @('avcodec', 'avformat', 'avutil')
        if ($VideoDecoderEnabled) { $requiredFamilies += 'swscale' }
        foreach ($required in $requiredFamilies) {
            if (-not $families.Contains($required)) {
                throw "The staged Windows package is missing the required FFmpeg '$required' runtime DLL."
            }
        }
    }
    $actual
}
