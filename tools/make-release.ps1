# Packages the standalone sega_gt_online.exe without game data, saves, or cache.
# On first launch the executable prompts for the player's European, US or Japanese Xbox ISO.
# Usage: source/tools/make-release.ps1 [-Version 1.0] [-OutDir <path>] [-Zip]
param(
    [string]$Version = (Get-Date -Format 'yyyy-MM-dd'),
    [string]$OutDir = '',
    [switch]$Zip
)
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
$gameRoot = Split-Path -Parent $projectRoot
$binaries = Join-Path $gameRoot 'binaries'
$exe = Join-Path $binaries 'sega_gt_online.exe'
if (-not (Test-Path -LiteralPath $exe))
{
    throw "Standalone executable not found: $exe"
}
if (-not $OutDir)
{
    $OutDir = Join-Path $gameRoot "release\sega_gt_online_$Version"
}
if (Test-Path -LiteralPath $OutDir)
{
    throw "Release folder already exists: $OutDir"
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
Copy-Item -LiteralPath $exe -Destination $OutDir
if ($Zip)
{
    Compress-Archive -Path (Join-Path $OutDir '*') -DestinationPath "$OutDir.zip"
    Write-Output "$OutDir.zip"
}
Write-Output $OutDir
exit 0
