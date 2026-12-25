<#
.SYNOPSIS
Automatically bumps the version (v1.0 -> v1.1 -> v1.2...), builds the standalone
sega_gt_online.exe with baked-in version metadata, authors bulleted release
notes from commits since the last tag, and publishes a GitHub Release.

.EXAMPLE
.\source\tools\publish_release.ps1 -DryRun
.\source\tools\publish_release.ps1
.\source\tools\publish_release.ps1 -Major
#>
param(
    [switch]$Major,
    [switch]$DryRun,
    [string]$Repo = 'PanosK92/sega_gt_online_recompilation',
    [string]$Token = $env:GITHUB_TOKEN
)

$ErrorActionPreference = 'Stop'
$sourceRoot = Split-Path -Parent $PSScriptRoot
$gameRoot = Split-Path -Parent $sourceRoot
$binariesDir = Join-Path $gameRoot 'binaries'

# 1. Determine the previous release tag and compute the next automatic version.
$lastTag = (git -C $sourceRoot tag -l 'v[0-9]*.[0-9]*' --sort=-v:refname | Select-Object -First 1)
if (-not $lastTag)
{
    $nextVersion = '1.0'
}
else
{
    $verBody = $lastTag.TrimStart('v', 'V')
    $parts = $verBody.Split('.')
    $maj = [int]$parts[0]
    $min = [int]$parts[1]
    if ($Major)
    {
        $nextVersion = "$($maj + 1).0"
    }
    else
    {
        $nextVersion = "$maj.$($min + 1)"
    }
}
$nextTag = "v$nextVersion"
$assetName = 'sega_gt_online.exe'

# 2. Collect bulleted commits since the previous release tag.
$hasCommits = $true
try
{
    git -C $sourceRoot rev-parse --verify HEAD 2>$null | Out-Null
    if ($LASTEXITCODE -ne 0) { $hasCommits = $false }
}
catch
{
    $hasCommits = $false
}

$commitLines = @()
if ($hasCommits)
{
    if ($lastTag)
    {
        $commitLines = @(git -C $sourceRoot log "${lastTag}..HEAD" --no-merges --pretty=format:"- %s (%h)")
    }
    else
    {
        $commitLines = @(git -C $sourceRoot log --no-merges --pretty=format:"- %s (%h)")
    }
}
if ($commitLines.Count -eq 0)
{
    $commitLines = @("- Initial standalone PC recompilation release")
}

$commitsBlock = ($commitLines -join "`n")
$releaseNotes = @"
## Sega GT Online Recompilation $nextTag

### What's Changed
$commitsBlock

---

### How to Install / Update
- **Already installed?** Just launch the app — it automatically detects **$nextTag**, updates ``$assetName`` in place, and relaunches it.
- **First time?** Download ``$assetName``, run it, and pick your own European, US or Japanese Sega GT Online Xbox ISO.
"@

Write-Output "Previous tag : $(if ($lastTag) { $lastTag } else { '(none - initial release)' })"
Write-Output "Next version : $nextTag"
Write-Output "Asset name   : $assetName"
Write-Output ""
Write-Output "=== Release Notes Preview ==="
Write-Output $releaseNotes
Write-Output "============================="

if ($DryRun)
{
    Write-Output "[DryRun] Stopping before build/tag/upload."
    exit 0
}

# 3. Stamp VERSION and build Release with the new version baked into the binary.
Set-Content -LiteralPath (Join-Path $sourceRoot 'VERSION') -Value $nextVersion -NoNewline -Encoding ASCII
& (Join-Path $PSScriptRoot 'build.ps1')

$builtExe = Join-Path $binariesDir 'sega_gt_online.exe'
if (-not (Test-Path -LiteralPath $builtExe))
{
    throw "Expected compiled executable at $builtExe"
}

$stageDir = Join-Path $sourceRoot ".local\release_${nextTag}"
if (Test-Path -LiteralPath $stageDir)
{
    Remove-Item -LiteralPath $stageDir -Recurse -Force
}
New-Item -ItemType Directory -Path $stageDir -Force | Out-Null

$stagedExe = Join-Path $stageDir $assetName
Copy-Item -LiteralPath $builtExe -Destination $stagedExe

$sha256 = (Get-FileHash -Algorithm SHA256 -LiteralPath $stagedExe).Hash.ToLowerInvariant()
$sumsPath = Join-Path $stageDir 'SHA256SUMS.txt'
Set-Content -LiteralPath $sumsPath -Value "$sha256  $assetName" -Encoding ASCII

$notesPath = Join-Path $stageDir 'release_notes.md'
Set-Content -LiteralPath $notesPath -Value $releaseNotes -Encoding UTF8

# 4. Publish GitHub Release (uses gh CLI if installed, otherwise GitHub REST API with GITHUB_TOKEN).
$ghCmd = Get-Command gh -ErrorAction SilentlyContinue
if ($ghCmd)
{
    Write-Output "Publishing $nextTag via GitHub CLI..."
    & gh release create $nextTag $stagedExe $sumsPath `
        --repo $Repo `
        --title "Sega GT Online Recompilation $nextTag" `
        --notes-file $notesPath
    if ($LASTEXITCODE -ne 0) { throw "gh release create failed" }
}
else
{
    if (-not $Token)
    {
        throw "Neither 'gh' CLI nor GITHUB_TOKEN is set. Staged assets are ready in: $stageDir"
    }
    $headers = @{
        Authorization = "Bearer $Token"
        Accept        = 'application/vnd.github+json'
        'User-Agent'  = 'SegaGTOnlinePublisher'
    }
    $payload = @{
        tag_name   = $nextTag
        name       = "Sega GT Online Recompilation $nextTag"
        body       = $releaseNotes
        draft      = $false
        prerelease = $false
    } | ConvertTo-Json -Depth 4

    Write-Output "Creating GitHub Release $nextTag via REST API..."
    $release = Invoke-RestMethod -Method Post -Uri "https://api.github.com/repos/$Repo/releases" `
        -Headers $headers -ContentType 'application/json' -Body $payload

    $uploadBase = ($release.upload_url -replace '\{\?name,label\}$', '')
    foreach ($file in @($stagedExe, $sumsPath))
    {
        $name = Split-Path -Leaf $file
        Write-Output "Uploading $name..."
        $uploadHeaders = $headers.Clone()
        $uploadHeaders['Content-Type'] = 'application/octet-stream'
        Invoke-RestMethod -Method Post -Uri "${uploadBase}?name=$([uri]::EscapeDataString($name))" `
            -Headers $uploadHeaders -InFile $file | Out-Null
    }
}

Write-Output "Published $nextTag successfully (SHA-256: $sha256)."
