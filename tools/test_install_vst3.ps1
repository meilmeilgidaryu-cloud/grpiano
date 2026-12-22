[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$BundlePath
)

$ErrorActionPreference = 'Stop'
$resolvedBundle = (Resolve-Path -LiteralPath $BundlePath -ErrorAction Stop).Path
$sourceBinary = Get-ChildItem -LiteralPath (Join-Path $resolvedBundle 'Contents') -Recurse -File |
    Where-Object { $_.Extension -eq '.vst3' } |
    Select-Object -First 1
if ($null -eq $sourceBinary) {
    throw "Source bundle does not contain a VST3 binary: $resolvedBundle"
}
$sourceHash = (Get-FileHash -LiteralPath $sourceBinary.FullName -Algorithm SHA256).Hash

$testRoot = Join-Path $env:TEMP ("FmvstPiano-VST3-Install-Test-" + [Guid]::NewGuid().ToString('N'))

try {
    & (Join-Path $PSScriptRoot 'install_vst3.ps1') -BundlePath $resolvedBundle -Destination $testRoot

    $installed = Join-Path $testRoot 'Fmvst Piano.vst3'
    if (-not (Test-Path -LiteralPath $installed -PathType Container)) {
        throw 'Installer did not create the VST3 bundle.'
    }
    $installedBinary = Get-ChildItem -LiteralPath (Join-Path $installed 'Contents') -Recurse -File |
        Where-Object { $_.Extension -eq '.vst3' } |
        Select-Object -First 1
    if ($null -eq $installedBinary) {
        throw 'Installed bundle does not contain the VST3 binary.'
    }
    $installedHash = (Get-FileHash -LiteralPath $installedBinary.FullName -Algorithm SHA256).Hash
    if ($installedHash -ne $sourceHash) {
        throw "Installed VST3 binary hash mismatch: $installedHash != $sourceHash"
    }

    & (Join-Path $PSScriptRoot 'install_vst3.ps1') -BundlePath $resolvedBundle -Destination $testRoot -Force

    $backup = Get-ChildItem -LiteralPath $testRoot -Directory -Filter 'Fmvst Piano.vst3.backup-*' |
        Select-Object -First 1
    if ($null -eq $backup) {
        throw 'Installer did not preserve the previous bundle during replacement.'
    }
    $backupBinary = Get-ChildItem -LiteralPath (Join-Path $backup.FullName 'Contents') -Recurse -File |
        Where-Object { $_.Extension -eq '.vst3' } |
        Select-Object -First 1
    if ($null -eq $backupBinary) {
        throw 'Upgrade backup does not contain the VST3 binary.'
    }
    $backupHash = (Get-FileHash -LiteralPath $backupBinary.FullName -Algorithm SHA256).Hash
    if ($backupHash -ne $sourceHash) {
        throw "Upgrade backup VST3 binary hash mismatch: $backupHash != $sourceHash"
    }

    & (Join-Path $PSScriptRoot 'uninstall_vst3.ps1') -Destination $testRoot -Confirm:$false

    if (Test-Path -LiteralPath $installed) {
        throw 'Uninstaller did not remove the VST3 bundle.'
    }

    Write-Host 'VST3 install, upgrade backup, and uninstall smoke test passed.'
}
finally {
    if (Test-Path -LiteralPath $testRoot) {
        Remove-Item -LiteralPath $testRoot -Recurse -Force
    }
}
