[CmdletBinding()]
param(
    [string]$BuildDir = "build-refactor",
    [string]$C5Image = "firmware/c5/c5-merged-flash_0x0.bin",
    [string]$C5Version = "",
    [string]$C5BuildDir = "",
    [string]$C5SourceDir = "",
    [string]$Output = ""
)

$ErrorActionPreference = "Stop"

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
function Get-ManifestPath([string]$Path) {
    $fullPath = [System.IO.Path]::GetFullPath($Path)
    $rootPrefix = $repoRoot.TrimEnd('\', '/') + [System.IO.Path]::DirectorySeparatorChar
    if ($fullPath.StartsWith($rootPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
        return $fullPath.Substring($rootPrefix.Length).Replace("\", "/")
    }
    return $fullPath.Replace("\", "/")
}

function Invoke-GitChecked([string]$WorkingDirectory, [string[]]$Arguments) {
    $savedPreference = $ErrorActionPreference
    $ErrorActionPreference = "SilentlyContinue"
    $output = (& git -C $WorkingDirectory @Arguments 2>$null)
    $exitCode = $LASTEXITCODE
    $ErrorActionPreference = $savedPreference
    if ($exitCode -ne 0) {
        throw "Git command failed in $WorkingDirectory"
    }
    return (($output) -join "`n").Trim()
}

function Test-PathWithin([string]$ChildPath, [string]$ParentPath) {
    $child = [System.IO.Path]::GetFullPath($ChildPath)
    $parentPrefix = [System.IO.Path]::GetFullPath($ParentPath).TrimEnd('\', '/') +
                    [System.IO.Path]::DirectorySeparatorChar
    return $child.StartsWith($parentPrefix, [System.StringComparison]::OrdinalIgnoreCase)
}

$buildDirPath = if ([System.IO.Path]::IsPathRooted($BuildDir)) {
    $BuildDir
} else {
    Join-Path $repoRoot $BuildDir
}
$resolvedBuildDir = (Resolve-Path $buildDirPath).Path
$flasherArgsPath = Join-Path $resolvedBuildDir "flasher_args.json"
$projectDescriptionPath = Join-Path $resolvedBuildDir "project_description.json"
if (-not (Test-Path -LiteralPath $flasherArgsPath -PathType Leaf)) {
    throw "Missing flasher_args.json in build directory: $resolvedBuildDir"
}
if (-not (Test-Path -LiteralPath $projectDescriptionPath -PathType Leaf)) {
    throw "Missing project_description.json in build directory: $resolvedBuildDir"
}

$flasherArgs = Get-Content -Raw -Encoding UTF8 -LiteralPath $flasherArgsPath | ConvertFrom-Json
$projectDescription = Get-Content -Raw -Encoding UTF8 -LiteralPath $projectDescriptionPath | ConvertFrom-Json
$artifacts = @()
foreach ($entry in $flasherArgs.flash_files.PSObject.Properties) {
    $artifactPath = Join-Path $resolvedBuildDir ([string]$entry.Value)
    if (-not (Test-Path -LiteralPath $artifactPath -PathType Leaf)) {
        throw "Missing P4 flash artifact: $artifactPath"
    }
    $file = Get-Item -LiteralPath $artifactPath
    $artifacts += [ordered]@{
        target = "esp32p4"
        offset = [string]$entry.Name
        path = Get-ManifestPath $file.FullName
        bytes = $file.Length
        sha256 = (Get-FileHash -Algorithm SHA256 -LiteralPath $file.FullName).Hash.ToLowerInvariant()
    }
}

$resolvedC5Image = if ([System.IO.Path]::IsPathRooted($C5Image)) {
    $C5Image
} else {
    Join-Path $repoRoot $C5Image
}
$c5Present = Test-Path -LiteralPath $resolvedC5Image -PathType Leaf
if ($c5Present) {
    $file = Get-Item -LiteralPath $resolvedC5Image
    $artifacts += [ordered]@{
        target = "esp32c5"
        offset = "0x0"
        path = Get-ManifestPath $file.FullName
        bytes = $file.Length
        sha256 = (Get-FileHash -Algorithm SHA256 -LiteralPath $file.FullName).Hash.ToLowerInvariant()
    }
}

$commit = Invoke-GitChecked $repoRoot @("rev-parse", "HEAD")
$statusText = Invoke-GitChecked $repoRoot @("status", "--porcelain", "--untracked-files=normal")
$gitDescribe = Invoke-GitChecked $repoRoot @("describe", "--tags", "--always", "--dirty")
$worktreeDirty = -not [string]::IsNullOrWhiteSpace($statusText)
$p4ProjectVersion = [string]$projectDescription.project_version
$p4VersionMatches = -not [string]::IsNullOrWhiteSpace($p4ProjectVersion) -and
                    $p4ProjectVersion -ceq $gitDescribe
$p4TargetValid = [string]$flasherArgs.extra_esptool_args.chip -eq "esp32p4" -and
                 [string]$projectDescription.target -eq "esp32p4"
$p4ProjectPathMatches = $false
try {
    $p4ProjectPath = (Resolve-Path -LiteralPath ([string]$projectDescription.project_path)).Path
    $p4ProjectPathMatches = $p4ProjectPath -ieq $repoRoot
} catch {
    $p4ProjectPathMatches = $false
}
$p4SourceVerified = (-not $worktreeDirty) -and $p4VersionMatches -and
                    $p4TargetValid -and $p4ProjectPathMatches
$modelPresent = @($artifacts | Where-Object {
    $_.target -eq "esp32p4" -and $_.path -match "(^|/)espdl_models/.+\.espdl$"
}).Count -gt 0

$c5MetadataPresent = $false
$c5TargetValid = $false
$c5ImageInBuildDir = $false
$c5ProjectPathMatches = $false
$c5SourceDirty = $null
$c5ProjectVersion = ""
$c5GitDescribe = ""
$c5GitCommit = ""
$c5VersionMatches = $false
$c5VersionClaimMatches = [string]::IsNullOrWhiteSpace($C5Version)
$c5SourceVerified = $false

if (-not [string]::IsNullOrWhiteSpace($C5BuildDir) -and
    -not [string]::IsNullOrWhiteSpace($C5SourceDir)) {
    try {
        $c5BuildCandidate = if ([System.IO.Path]::IsPathRooted($C5BuildDir)) {
            $C5BuildDir
        } else {
            Join-Path $repoRoot $C5BuildDir
        }
        $c5SourceCandidate = if ([System.IO.Path]::IsPathRooted($C5SourceDir)) {
            $C5SourceDir
        } else {
            Join-Path $repoRoot $C5SourceDir
        }
        $resolvedC5BuildDir = (Resolve-Path -LiteralPath $c5BuildCandidate).Path
        $resolvedC5SourceDir = (Resolve-Path -LiteralPath $c5SourceCandidate).Path
        $c5ProjectDescriptionPath = Join-Path $resolvedC5BuildDir "project_description.json"
        $c5FlasherArgsPath = Join-Path $resolvedC5BuildDir "flasher_args.json"
        if ((Test-Path -LiteralPath $c5ProjectDescriptionPath -PathType Leaf) -and
            (Test-Path -LiteralPath $c5FlasherArgsPath -PathType Leaf)) {
            $c5ProjectDescription = Get-Content -Raw -Encoding UTF8 -LiteralPath $c5ProjectDescriptionPath |
                                    ConvertFrom-Json
            $c5FlasherArgs = Get-Content -Raw -Encoding UTF8 -LiteralPath $c5FlasherArgsPath |
                             ConvertFrom-Json
            $c5MetadataPresent = $true
            $c5TargetValid = [string]$c5ProjectDescription.target -eq "esp32c5" -and
                             [string]$c5FlasherArgs.extra_esptool_args.chip -eq "esp32c5"
            $resolvedMetadataProjectPath =
                (Resolve-Path -LiteralPath ([string]$c5ProjectDescription.project_path).Trim()).Path
            $c5ProjectPathMatches = $resolvedMetadataProjectPath -ieq $resolvedC5SourceDir
            $c5ProjectVersion = [string]$c5ProjectDescription.project_version
            $c5GitCommit = Invoke-GitChecked $resolvedC5SourceDir @("rev-parse", "HEAD")
            $c5GitDescribe = Invoke-GitChecked $resolvedC5SourceDir @(
                "describe", "--tags", "--always", "--dirty"
            )
            $c5StatusText = Invoke-GitChecked $resolvedC5SourceDir @(
                "status", "--porcelain", "--untracked-files=normal"
            )
            $c5SourceDirty = -not [string]::IsNullOrWhiteSpace($c5StatusText)
            $c5VersionMatches = -not [string]::IsNullOrWhiteSpace($c5ProjectVersion) -and
                                $c5ProjectVersion -ceq $c5GitDescribe
            $c5VersionClaimMatches = [string]::IsNullOrWhiteSpace($C5Version) -or
                                     $C5Version -ceq $c5ProjectVersion
            if ($c5Present) {
                $c5ImageFullPath = (Get-Item -LiteralPath $resolvedC5Image).FullName
                $c5ImageInBuildDir = Test-PathWithin $c5ImageFullPath $resolvedC5BuildDir
            }
            $c5SourceVerified = $c5MetadataPresent -and $c5TargetValid -and
                                $c5ProjectPathMatches -and (-not $c5SourceDirty) -and
                                $c5VersionMatches -and $c5VersionClaimMatches -and
                                $c5ImageInBuildDir
        }
    } catch {
        $c5SourceVerified = $false
    }
}

$qualificationFailures = @()
if ($worktreeDirty) { $qualificationFailures += "p4_worktree_dirty" }
if (-not $p4TargetValid) { $qualificationFailures += "p4_target_invalid" }
if (-not $p4ProjectPathMatches) { $qualificationFailures += "p4_project_path_mismatch" }
if (-not $p4VersionMatches) { $qualificationFailures += "p4_project_version_mismatch" }
if (-not $modelPresent) { $qualificationFailures += "p4_model_missing" }
if (-not $c5Present) { $qualificationFailures += "c5_image_missing" }
if (-not $c5MetadataPresent) { $qualificationFailures += "c5_build_metadata_missing" }
if ($c5MetadataPresent -and -not $c5TargetValid) { $qualificationFailures += "c5_target_invalid" }
if ($c5MetadataPresent -and -not $c5ProjectPathMatches) {
    $qualificationFailures += "c5_project_path_mismatch"
}
if ($c5MetadataPresent -and $c5SourceDirty) { $qualificationFailures += "c5_worktree_dirty" }
if ($c5MetadataPresent -and -not $c5VersionMatches) {
    $qualificationFailures += "c5_project_version_mismatch"
}
if (-not $c5VersionClaimMatches) { $qualificationFailures += "c5_version_claim_mismatch" }
if ($c5Present -and -not $c5ImageInBuildDir) {
    $qualificationFailures += "c5_image_not_from_build_dir"
}

$manifest = [ordered]@{
    schema_version = 2
    generated_at_utc = [DateTime]::UtcNow.ToString("o")
    git_commit = $commit
    git_describe = $gitDescribe
    worktree_dirty = $worktreeDirty
    p4_target = [string]$flasherArgs.extra_esptool_args.chip
    p4_target_valid = $p4TargetValid
    p4_project_version = $p4ProjectVersion
    p4_project_version_matches_git = $p4VersionMatches
    p4_project_path_matches = $p4ProjectPathMatches
    p4_source_verified = $p4SourceVerified
    model_present = $modelPresent
    p4_flash_settings = $flasherArgs.flash_settings
    c5_version_claim = $C5Version
    c5_project_version = $c5ProjectVersion
    c5_git_commit = $c5GitCommit
    c5_git_describe = $c5GitDescribe
    c5_build_metadata_present = $c5MetadataPresent
    c5_target_valid = $c5TargetValid
    c5_project_path_matches = $c5ProjectPathMatches
    c5_worktree_dirty = $c5SourceDirty
    c5_project_version_matches_git = $c5VersionMatches
    c5_version_claim_matches = $c5VersionClaimMatches
    c5_image_in_build_dir = $c5ImageInBuildDir
    c5_source_verified = $c5SourceVerified
    qualification_failures = $qualificationFailures
    release_qualified = $p4SourceVerified -and $modelPresent -and
                        $c5Present -and $c5SourceVerified
    artifacts = $artifacts
}

if ([string]::IsNullOrWhiteSpace($Output)) {
    $Output = Join-Path $resolvedBuildDir "release_manifest.json"
} elseif (-not [System.IO.Path]::IsPathRooted($Output)) {
    $Output = Join-Path $repoRoot $Output
}

$manifest | ConvertTo-Json -Depth 8 | Set-Content -Encoding UTF8 -LiteralPath $Output
Write-Output "Release manifest: $Output"
Write-Output "Release qualified: $($manifest.release_qualified)"
