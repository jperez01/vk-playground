# Runs clang-tidy on project sources; any finding fails. Needs a configured Ninja build tree.
#Requires -Version 7.0
[CmdletBinding()]
param(
    [string]$BuildDirectory = 'cmake-build-relwithdebinfo',
    [string]$ClangTidy = 'clang-tidy'
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false

$root = Split-Path $PSScriptRoot -Parent
$database = Join-Path ([IO.Path]::GetFullPath($BuildDirectory, $root)) 'compile_commands.json'
if (-not (Test-Path -LiteralPath $database -PathType Leaf)) { throw "Missing $database; configure CMake with Ninja first." }

$projectSource = '^' + [regex]::Escape($root.Replace('\', '/')) + '/(src|shared|exercises|tests)/.*\.cpp$'
$entries = @(Get-Content -LiteralPath $database -Raw | ConvertFrom-Json |
    Where-Object { $_.file.Replace('\', '/') -match $projectSource })
if ($entries.Count -eq 0) { throw "No project sources in $database" }

# clang cannot read MSVC precompiled headers or combine AddressSanitizer with the debug runtime, so drop those flags.
foreach ($entry in $entries) { $entry.command = $entry.command -replace '\s"?[/-](Yu|Yc|Fp|FI|fsanitize=)[^"\s]*"?', '' }

$work = Join-Path ([IO.Path]::GetTempPath()) ('clang-tidy-' + [guid]::NewGuid().ToString('N'))
$null = New-Item -ItemType Directory -Path $work
try {
    ConvertTo-Json -InputObject $entries | Set-Content -LiteralPath (Join-Path $work 'compile_commands.json') -Encoding utf8NoBOM
    $failed = @($entries.file | ForEach-Object -ThrottleLimit ([Environment]::ProcessorCount) -Parallel {
        $output = & $using:ClangTidy -p $using:work --quiet '--warnings-as-errors=*' $_ 2>&1 | Out-String
        if ($LASTEXITCODE -ne 0) {
            Write-Host $output
            $_
        }
    })
} finally {
    Remove-Item -LiteralPath $work -Recurse -Force
}

if ($failed.Count -gt 0) {
    Write-Host "clang-tidy failed for $($failed.Count) of $($entries.Count) files:"
    $failed | Sort-Object | ForEach-Object { Write-Host "  $_" }
    exit 1
}
Write-Host "clang-tidy passed for $($entries.Count) files."
