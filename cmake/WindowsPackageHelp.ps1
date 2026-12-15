# Resolve packaged Markdown links without changing the source guides.
function Resolve-ContainerWindowsHelpPath {
    param([string]$RootPrefix, [string]$Directory, [string]$RelativePath)

    if ($RelativePath -match '^[\\/]|[\\:]|[\x00-\x1f]') { return }
    try {
        $path = [IO.Path]::GetFullPath([IO.Path]::Combine($Directory, $RelativePath))
    } catch {
        return
    }
    if ($path.StartsWith($RootPrefix, [StringComparison]::OrdinalIgnoreCase)) { return $path }
    if ($path.Equals($RootPrefix.TrimEnd([IO.Path]::DirectorySeparatorChar),
            [StringComparison]::OrdinalIgnoreCase)) { return $RootPrefix }
}

function Assert-ContainerWindowsHelpPlainPath {
    param([string]$Path, [string]$RootPrefix)

    $current = $Path
    while ($current.StartsWith($RootPrefix, [StringComparison]::OrdinalIgnoreCase)) {
        if ([IO.File]::GetAttributes($current) -band [IO.FileAttributes]::ReparsePoint) {
            throw "Package help cannot use a linked file or directory at '$current'."
        }
        $current = [IO.Path]::GetDirectoryName($current)
    }
}

function Resolve-ContainerWindowsHelpLink {
    param([string]$Destination, [bool]$Image, [string]$SourcePage, [string]$StagedPage,
        [string]$SourcePrefix, [string]$StagingPrefix, [System.Collections.IDictionary]$Targets,
        [string]$SourceCommit)

    if ($Destination -match '^[?#]') { return $Destination }
    if ($Destination -match '^(?://|[a-z][a-z0-9+.-]*:)') {
        $uri = $null
        $webAddress = if ($Destination.StartsWith('//')) { "https:$Destination" } else { $Destination }
        $web = [Uri]::TryCreate($webAddress, [UriKind]::Absolute, [ref]$uri) -and
            $uri.Scheme -in @('http', 'https') -and $uri.Host
        if (!$web -and $Destination -notmatch '^mailto:[^/?#\s]') {
            $page = $StagedPage.Substring($StagingPrefix.Length)
            throw "Invalid external Markdown link '$Destination' in packaged guide '$page'."
        }
        return $Destination
    }

    $address = [regex]::Match($Destination, '^(?<path>[^?#]*)(?<suffix>.*)$')
    $reference = [Uri]::UnescapeDataString($address.Groups['path'].Value)
    $pageDirectory = [IO.Path]::GetDirectoryName($StagedPage)
    $local = Resolve-ContainerWindowsHelpPath $StagingPrefix $pageDirectory $reference
    if ($local -and (Test-Path -LiteralPath $local)) {
        Assert-ContainerWindowsHelpPlainPath $local $StagingPrefix
        return $Destination
    }

    $source = Resolve-ContainerWindowsHelpPath $SourcePrefix ([IO.Path]::GetDirectoryName($SourcePage)) $reference
    if ((!$source -or !(Test-Path -LiteralPath $source)) -and $local) {
        # Some guides, such as the root Quick Start, are authored for the
        # package layout and do not use their source directory as link base.
        $source = Resolve-ContainerWindowsHelpPath $SourcePrefix $SourcePrefix $local.Substring($StagingPrefix.Length)
    }
    if (!$source -or !(Test-Path -LiteralPath $source)) {
        $page = $StagedPage.Substring($StagingPrefix.Length)
        throw "Cannot resolve Markdown link '$Destination' in packaged guide '$page'. Stage its target or correct the source link."
    }
    Assert-ContainerWindowsHelpPlainPath $source $SourcePrefix
    $sourceRelative = $source.Substring($SourcePrefix.Length).Replace('\', '/')

    $packagedTarget = $Targets[$source]
    # Keep one copy per referenced illustration, including ordinary links to
    # full-size images. Never copy surrounding scene files or capture receipts.
    if ($sourceRelative -match '^docs/(images/.+\.(?:png|jpe?g|webp|gif))\z' -and [IO.File]::Exists($source)) {
        $packagedTarget = Resolve-ContainerWindowsHelpPath $StagingPrefix $StagingPrefix $Matches[1]
        if (!$packagedTarget) { throw "Invalid package image path '$sourceRelative'." }
        if (![IO.File]::Exists($packagedTarget)) {
            # Validate the deepest existing ancestor before creating any directories.
            $parent = [IO.Path]::GetDirectoryName($packagedTarget)
            $existing = $parent
            while (![IO.Directory]::Exists($existing)) {
                $existing = [IO.Path]::GetDirectoryName($existing)
            }
            Assert-ContainerWindowsHelpPlainPath $existing $StagingPrefix
            [void][IO.Directory]::CreateDirectory($parent)
            [IO.File]::Copy($source, $packagedTarget)
        }
    } elseif (!$packagedTarget) {
        $packagedTarget = Resolve-ContainerWindowsHelpPath $StagingPrefix $StagingPrefix $sourceRelative
    }
    if ($packagedTarget -and (Test-Path -LiteralPath $packagedTarget)) {
        Assert-ContainerWindowsHelpPlainPath $packagedTarget $StagingPrefix
        $separator = [IO.Path]::DirectorySeparatorChar
        $pageUri = [Uri]($pageDirectory.TrimEnd($separator) + $separator)
        $target = $pageUri.MakeRelativeUri([Uri]$packagedTarget).OriginalString
    } else {
        $repository = 'semihguresci/VulkanSceneRenderer'
        $encoded = (($sourceRelative -split '[/\\]') | ForEach-Object { [Uri]::EscapeDataString($_) }) -join '/'
        if (Test-Path -LiteralPath $source -PathType Container) {
            $target = "https://github.com/$repository/tree/$SourceCommit/$encoded"
        } elseif ($Image) {
            $target = "https://raw.githubusercontent.com/$repository/$SourceCommit/$encoded"
        } else {
            $target = "https://github.com/$repository/blob/$SourceCommit/$encoded"
        }
    }
    return $target + $address.Groups['suffix'].Value
}

function Update-ContainerWindowsHelpLinks {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$SourceDirectory,
        [Parameter(Mandatory = $true)][string]$StagingDirectory,
        [Parameter(Mandatory = $true)][System.Collections.IDictionary]$GuidePaths,
        [Parameter(Mandatory = $true)][ValidatePattern('\A(?:[a-f0-9]{40}|[a-f0-9]{64})\z')][string]$SourceCommit
    )

    $sourceRoot = (Resolve-Path -LiteralPath $SourceDirectory).ProviderPath
    $stagingRoot = (Resolve-Path -LiteralPath $StagingDirectory).ProviderPath
    $separator = [IO.Path]::DirectorySeparatorChar
    $sourcePrefix = $sourceRoot.TrimEnd($separator) + $separator
    $stagingPrefix = $stagingRoot.TrimEnd($separator) + $separator
    if ([IO.File]::GetAttributes($stagingRoot) -band [IO.FileAttributes]::ReparsePoint) {
        throw "Package help cannot use a linked staging directory at '$stagingRoot'."
    }

    $targets = @{}
    foreach ($entry in $GuidePaths.GetEnumerator()) {
        $sourcePage = Resolve-ContainerWindowsHelpPath $sourcePrefix $sourcePrefix $entry.Key
        $stagedPage = Resolve-ContainerWindowsHelpPath $stagingPrefix $stagingPrefix $entry.Value
        if (!$sourcePage -or !$stagedPage -or !(Test-Path -LiteralPath $sourcePage -PathType Leaf) -or
            !(Test-Path -LiteralPath $stagedPage -PathType Leaf)) {
            throw "Package help mapping '$($entry.Key)' to '$($entry.Value)' requires existing files under the source and staging directories."
        }
        Assert-ContainerWindowsHelpPlainPath $stagedPage $stagingPrefix
        $targets[$sourcePage] = $stagedPage
    }

    # Inline links and images may use angle-bracket destinations or a quoted
    # title. Match same-line inline code first so sample syntax is not rewritten.
    $pattern = @'
(?<code>(?<!\x60)(?<ticks>\x60+)(?!\x60).*?(?<!\x60)\k<ticks>(?!\x60))|(?<begin>(?<!\\)(?<image>!)?\[(?:\\.|[^\[\]\\\r\n])*\]\([ \t]*)(?<destination><[^>\r\n]+>|[^()\s<>]+)(?<end>(?:[ \t]+(?:"[^"\r\n]*"|'[^'\r\n]*'))?[ \t]*\))
'@
    $links = [regex]::new($pattern)
    $replaceLink = [System.Text.RegularExpressions.MatchEvaluator]{
        param($match)
        if ($match.Groups['code'].Success) { return $match.Value }
        $destination = $match.Groups['destination'].Value
        $angle = $destination.StartsWith('<')
        if ($angle) { $destination = $destination.Substring(1, $destination.Length - 2) }
        $arguments = @{
            Destination = $destination
            Image = $match.Groups['image'].Success
            SourcePage = $sourcePage
            StagedPage = $stagedPage
            SourcePrefix = $sourcePrefix
            StagingPrefix = $stagingPrefix
            Targets = $targets
            SourceCommit = $SourceCommit
        }
        $target = Resolve-ContainerWindowsHelpLink @arguments
        if ($target -ceq $destination) { return $match.Value }
        if ($angle) { $target = '<' + $target + '>' }
        return $match.Groups['begin'].Value + $target + $match.Groups['end'].Value
    }

    foreach ($entry in $targets.GetEnumerator()) {
        $sourcePage = $entry.Key
        $stagedPage = $entry.Value
        $contents = [IO.File]::ReadAllText($stagedPage)
        $updated = [Text.StringBuilder]::new()
        $fence = ''
        foreach ($line in [regex]::Split($contents, '(?<=\n)')) {
            $marker = [regex]::Match($line, '^ {0,3}(?<fence>\x60{3,}|~{3,})(?<tail>[^\r\n]*)')
            if ($marker.Success -and ($fence -or $marker.Groups['fence'].Value[0] -eq '~' -or
                    $marker.Groups['tail'].Value -notmatch '\x60')) {
                $candidate = $marker.Groups['fence'].Value
                if (!$fence) {
                    $fence = $candidate
                } elseif ($candidate.StartsWith($fence) -and !$marker.Groups['tail'].Value.Trim()) {
                    $fence = ''
                }
                [void]$updated.Append($line)
            } elseif ($fence) {
                [void]$updated.Append($line)
            } else {
                [void]$updated.Append($links.Replace($line, $replaceLink))
            }
        }
        $result = $updated.ToString()
        if ($result -cne $contents) {
            [IO.File]::WriteAllText($stagedPage, $result)
        }
    }
}
