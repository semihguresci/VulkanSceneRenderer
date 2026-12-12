# Both product and robotics profiles must execute every named CTest.
function Invoke-RequiredCtests {
    param([string]$Build, [string]$Configuration, [string]$Evidence, [string[]]$Tests)
    if (-not $Tests.Count) { throw 'Required CTest selection is empty.' }
    $filter = '^(' + (($Tests | ForEach-Object { [regex]::Escape($_) }) -join '|') + ')$'
    $options = @('--test-dir', $Build, '-C', $Configuration, '-R', $filter)
    $listing = ctest @options --show-only=json-v1
    if ($LASTEXITCODE -ne 0) { throw "CTest inventory failed for $Build." }
    $registered = @(($listing -join "`n" | ConvertFrom-Json).tests.name)
    $missing = @($Tests | Where-Object { $_ -cnotin $registered })
    if ($missing.Count) { throw "Missing CTest registrations: $($missing -join ', ')." }

    $junit = Join-Path $Evidence 'ctest.junit.xml'
    ctest @options --no-tests=error --output-on-failure --output-junit $junit
    if ($LASTEXITCODE -ne 0) { throw "CTest failed. See $junit." }
    [xml]$report = Get-Content -Raw -LiteralPath $junit
    $ran = @($report.SelectNodes('/testsuite/testcase[@status="run" and not(skipped)]') |
        ForEach-Object { $_.GetAttribute('name') })
    $omitted = @($Tests | Where-Object { $_ -cnotin $ran })
    if ($omitted.Count) { throw "Expected tests did not run: $($omitted -join ', ')." }
}

# CTest records the exit code of the executable. GoogleTest can return zero
# when an individual case skipped or a filter selected nothing.
function Assert-GoogleTestReport {
    param([string]$Path, [string[]]$RequiredCases = @())
    [xml]$report = Get-Content -Raw -LiteralPath $Path
    $cases = @($report.SelectNodes('/testsuites/testsuite/testcase'))
    if (-not $cases.Count) { throw "No GoogleTest cases in $Path." }
    $ran = foreach ($case in $cases) {
        $name = $case.GetAttribute('classname') + '.' + $case.GetAttribute('name')
        if ($case.GetAttribute('status') -ne 'run' -or $case.GetAttribute('result') -ne 'completed' -or
            $case.SelectSingleNode('skipped|failure|error')) {
            throw "GoogleTest case $name did not complete successfully in $Path."
        }
        $name
    }
    $missing = @($RequiredCases | Where-Object { $_ -cnotin $ran })
    if ($missing.Count) { throw "Missing GoogleTest cases: $($missing -join ', ')." }
}
