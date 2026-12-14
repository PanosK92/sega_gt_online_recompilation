param(
    [string]$Generator = '',
    [string]$Python = ''
)
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
if (-not $Generator)
{
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path -LiteralPath $vswhere)
    {
        $major = (& $vswhere -latest -property installationVersion).Split('.')[0]
        $Generator = switch ($major)
        {
            '18' { 'Visual Studio 18 2026' }
            '17' { 'Visual Studio 17 2022' }
            default { 'Visual Studio 18 2026' }
        }
    }
    else
    {
        $Generator = 'Visual Studio 18 2026'
    }
}
$archive = Join-Path $projectRoot '.local\SDL-release-3.4.16.zip'
$source = Join-Path $projectRoot '.local\SDL-release-3.4.16'
$build = Join-Path $projectRoot '.local\sdl-gpu-build'
$install = Join-Path $projectRoot '.local\SDL3-3.4.16'
New-Item -ItemType Directory -Path (Join-Path $projectRoot '.local') -Force | Out-Null

function Invoke-Python([string[]]$ScriptArgs)
{
    if ($Python)
    {
        & $Python @ScriptArgs
    }
    elseif (Get-Command py -ErrorAction SilentlyContinue)
    {
        & py -3 @ScriptArgs
    }
    else
    {
        & python @ScriptArgs
    }
    if ($LASTEXITCODE -ne 0) { throw "Python command failed: $($ScriptArgs -join ' ')" }
}

if (!(Test-Path -LiteralPath $archive))
{
    Invoke-WebRequest 'https://github.com/libsdl-org/SDL/archive/refs/tags/release-3.4.16.zip' -OutFile $archive
}
if ((Get-FileHash -Algorithm SHA256 -LiteralPath $archive).Hash -ne '547AF2E721E8FC1A60F17ACBB01CF6B65A6FA2022D885746B776E2D867ADC2B1')
{
    throw 'Unexpected SDL source archive fingerprint'
}
if (!(Test-Path -LiteralPath $source))
{
    Expand-Archive -LiteralPath $archive -DestinationPath (Join-Path $projectRoot '.local')
}

$patches = @(
    'patch_sdl_timing.py',
    'patch_sdl_hdr.py',
    'patch_sdl_live_display.py',
    'patch_sdl_dlss.py',
    'patch_sdl_descriptors.py',
    'patch_sdl_tracking.py',
    'patch_sdl_audio.py',
    'patch_sdl_frame_generation.py'
)
foreach ($patch in $patches)
{
    Invoke-Python @((Join-Path $PSScriptRoot $patch), $source)
}

# Recreate configuration so moving the project cannot retain old absolute paths.
cmake --fresh -S $source -B $build -G $Generator -A x64 `
    -DSDL_TESTS=OFF -DSDL_TEST_LIBRARY=OFF -DSDL_SHARED=ON -DSDL_STATIC=OFF `
    "-DCMAKE_INSTALL_PREFIX=$install"
if ($LASTEXITCODE -ne 0) { throw 'SDL configuration failed' }
cmake --build $build --config Release --parallel 12
if ($LASTEXITCODE -ne 0) { throw 'SDL build failed' }
cmake --install $build --config Release
if ($LASTEXITCODE -ne 0) { throw 'SDL install failed' }
