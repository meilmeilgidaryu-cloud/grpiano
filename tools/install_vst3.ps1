[CmdletBinding()]
param(
    [string]$BundlePath = (Join-Path $PSScriptRoot 'Fmvst Piano.vst3'),
    [string]$Destination = (Join-Path ([Environment]::GetFolderPath('CommonProgramFiles')) 'VST3'),
    [switch]$Force
)

$ErrorActionPreference = 'Stop'

$bundle = (Resolve-Path -LiteralPath $BundlePath -ErrorAction Stop).Path
if (-not (Test-Path -LiteralPath $bundle -PathType Container) -or
    -not $bundle.EndsWith('.vst3', [StringComparison]::OrdinalIgnoreCase)) {
    throw "BundlePath must point to a .vst3 bundle directory: $BundlePath"
}

$binary = Get-ChildItem -LiteralPath (Join-Path $bundle 'Contents') -Recurse -File |
    Where-Object { $_.Extension -eq '.vst3' } |
    Select-Object -First 1
if ($null -eq $binary) {
    throw "The VST3 binary is missing from bundle: $bundle"
}

$destinationPath = [IO.Path]::GetFullPath($Destination)
$target = Join-Path $destinationPath 'Fmvst Piano.vst3'
$stage = Join-Path $destinationPath 'Fmvst Piano.vst3.installing'
$backup = $null

New-Item -ItemType Directory -Path $destinationPath -Force | Out-Null
if (Test-Path -LiteralPath $target) {
    if (-not $Force) {
        throw "The plugin already exists at '$target'. Re-run with -Force to replace it."
    }
    $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
    $backup = "$target.backup-$stamp"
}

if (Test-Path -LiteralPath $stage) {
    Remove-Item -LiteralPath $stage -Recurse -Force
}

try {
    Copy-Item -LiteralPath $bundle -Destination $stage -Recurse
    if ($backup) {
        Move-Item -LiteralPath $target -Destination $backup
    }
    Move-Item -LiteralPath $stage -Destination $target
}
catch {
    if ($backup -and (Test-Path -LiteralPath $backup) -and
        -not (Test-Path -LiteralPath $target)) {
        Move-Item -LiteralPath $backup -Destination $target
    }
    if (Test-Path -LiteralPath $stage) {
        Remove-Item -LiteralPath $stage -Recurse -Force
    }
    throw
}

Write-Host "Installed Fmvst Piano VST3 to: $target"
if ($backup) {
    Write-Host "Previous version kept at: $backup"
}
Write-Host 'Restart or rescan VST3 plug-ins in your DAW.'
