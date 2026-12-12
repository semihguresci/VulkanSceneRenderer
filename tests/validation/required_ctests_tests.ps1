[CmdletBinding()]
param([Parameter(Mandatory)][string]$WorkDirectory)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'RequiredCtests.ps1')

function Assert-Rejection([scriptblock]$Action, [string]$Expected) {
    try { & $Action }
    catch {
        if (-not $_.Exception.Message.Contains($Expected)) { throw }
        Write-Host "Rejected as expected: $Expected"
        return
    }
    throw "Accepted an invalid profile. Expected $Expected"
}

$work = (New-Item -ItemType Directory -Force -Path $WorkDirectory).FullName
$cmake = (Get-Command cmake -CommandType Application | Select-Object -First 1).Source.Replace('\', '/')
@"
add_test(ok "$cmake" "-E" "true")
add_test(skipped "$cmake" "-E" "false")
set_tests_properties(skipped PROPERTIES SKIP_RETURN_CODE 1)
"@ | Set-Content -LiteralPath (Join-Path $work 'CTestTestfile.cmake') -Encoding utf8
$options = @{ Build = $work; Configuration = 'Release'; Evidence = $work }
Invoke-RequiredCtests @options -Tests @('ok')
Assert-Rejection { Invoke-RequiredCtests @options -Tests @() } 'selection is empty'
Assert-Rejection { Invoke-RequiredCtests @options -Tests @('ok', 'missing') } 'Missing CTest registrations: missing'
Assert-Rejection { Invoke-RequiredCtests @options -Tests @('ok', 'skipped') } 'Expected tests did not run: skipped'

$report = Join-Path $work 'gtest.xml'
'<testsuites><testsuite><testcase classname="Media" name="Decode" status="run" result="skipped"><skipped/></testcase></testsuite></testsuites>' |
    Set-Content -LiteralPath $report -Encoding utf8
Assert-Rejection { Assert-GoogleTestReport -Path $report } 'Media.Decode did not complete'
'<testsuites><testsuite><testcase classname="Media" name="Decode" status="run" result="completed"/></testsuite></testsuites>' |
    Set-Content -LiteralPath $report -Encoding utf8
Assert-GoogleTestReport -Path $report -RequiredCases @('Media.Decode')
Assert-Rejection { Assert-GoogleTestReport -Path $report -RequiredCases @('Media.Seek') } 'Missing GoogleTest cases: Media.Seek'
