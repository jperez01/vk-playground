# Runs each doctest test case in its own process, several at once, and prints the output of those that fail.
#Requires -Version 7.0
[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [string]$Executable,
    [ValidateRange(1, 64)]
    [int]$Processes = [Environment]::ProcessorCount
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false

$program = (Resolve-Path -LiteralPath $Executable).Path
$listing = @(& $program --list-test-cases --no-colors)
if ($LASTEXITCODE -ne 0) { throw "$program could not list its tests ($LASTEXITCODE)." }
$names = @($listing | Where-Object { $_ -and $_ -notmatch '^(\[doctest\]|=+$)' })
if ($names.Count -eq 0) { throw "$program has no tests." }

$failed = @(1..$names.Count | ForEach-Object -ThrottleLimit $Processes -Parallel {
    $name = ($using:names)[$_ - 1]
    $timer = [Diagnostics.Stopwatch]::StartNew()
    $output = & $using:program "--first=$_" "--last=$_" --no-colors 2>&1 | Out-String
    $exitCode = $LASTEXITCODE
    $seconds = $timer.Elapsed.TotalSeconds.ToString('0.0').PadLeft(6)
    if ($exitCode -eq 0) {
        Write-Host "passed ${seconds}s  $name"
    } else {
        Write-Host "$output`nFAILED ${seconds}s  $name (exit code $exitCode)"
        $name
    }
})

if ($failed.Count -gt 0) {
    Write-Host "$($failed.Count) of $($names.Count) tests failed:"
    $failed | Sort-Object | ForEach-Object { Write-Host "  $_" }
    exit 1
}
Write-Host "All $($names.Count) tests passed."
