param(
    [string]$BuildDirectory = '',
    [string]$Generator = '',
    [string]$Config = 'Release'
)
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
if (-not $BuildDirectory)
{
    $BuildDirectory = Join-Path $projectRoot '.local\build-native'
}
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
$publish = if (Test-Path -LiteralPath (Join-Path (Split-Path -Parent $projectRoot) 'binaries')) { 'ON' } else { 'OFF' }
cmake -S $projectRoot -B $BuildDirectory -G $Generator -A x64 "-DSGT_PUBLISH=$publish"
if ($LASTEXITCODE -ne 0) { throw 'CMake configuration failed' }
cmake --build $BuildDirectory --config $Config
if ($LASTEXITCODE -ne 0) { throw 'Recompilation build failed' }
