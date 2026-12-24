# Gives a GitHub runner, which has no GPU, Mesa's CPU Vulkan driver (lavapipe), the Vulkan loader and the validation layer.
# Run after prepare-windows.ps1. It writes to HKLM, so do not run it on your own machine.
#Requires -Version 7.0
[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [string]$ToolsDirectory
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true

if (-not $env:GITHUB_ACTIONS) { throw 'This script changes machine-wide settings and only runs in GitHub Actions.' }

function Get-PinnedFile([string]$Url, [string]$Sha256, [string]$Name) {
    $file = Join-Path $ToolsDirectory $Name
    Invoke-WebRequest -Uri $Url -OutFile $file -MaximumRetryCount 5 -RetryIntervalSec 5
    $actual = (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash
    if ($actual -ne $Sha256) { throw "SHA256 mismatch for ${Url}: $actual" }
    return $file
}

$null = New-Item -ItemType Directory -Path $ToolsDirectory -Force
$mesa = Get-PinnedFile 'https://github.com/pal1000/mesa-dist-win/releases/download/26.2.6/mesa3d-26.2.6-release-msvc.7z' `
    'b2e00615feaba45942343c265cc8c5f576142ca682c1ac6661922d4b72492877' 'mesa.7z'
$runtime = Get-PinnedFile 'https://sdk.lunarg.com/sdk/download/1.4.350.0/windows/vulkan-runtime-components.zip' `
    '23ce69f32cef3e2799617e2b1776cd0c71030d23a91f8375821cc40d76b185b9' 'vulkan-runtime.zip'

7z e $mesa "-o$ToolsDirectory" -y 'x64/vulkan_lvp.dll' 'x64/lvp_icd.x86_64.json' | Out-Null
7z e $runtime "-o$ToolsDirectory" -y 'VulkanRT-X64-1.4.350.0-Components/x64/vulkan-1.dll' | Out-Null
$driver = Join-Path $ToolsDirectory 'lvp_icd.x86_64.json'
foreach ($file in @($driver, (Join-Path $ToolsDirectory 'vulkan_lvp.dll'), (Join-Path $ToolsDirectory 'vulkan-1.dll'))) {
    if (-not (Test-Path -LiteralPath $file -PathType Leaf)) { throw "Missing after extraction: $file" }
}

# Runner processes are elevated, and the loader ignores VK_DRIVER_FILES and VK_LAYER_PATH for those.
$vulkan = 'HKLM:\SOFTWARE\Khronos\Vulkan'
$null = New-Item -Path "$vulkan\Drivers", "$vulkan\ExplicitLayers" -Force
$null = New-ItemProperty -Path "$vulkan\Drivers" -Name $driver -Value 0 -PropertyType DWord -Force
$null = New-ItemProperty -Path "$vulkan\ExplicitLayers" -Name (Join-Path $env:VULKAN_SDK 'Bin') -Value 0 -PropertyType DWord -Force
$ToolsDirectory >> $env:GITHUB_PATH
