[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$BundlePath
)

$ErrorActionPreference = 'Stop'
$testRoot = Join-Path $env:TEMP ("FmvstPiano-VST3-Install-Test-" + [Guid]::NewGuid().ToString('N'))

try {
    & (Join-Path $PSScriptRoot 'install_vst3.ps1') -BundlePath $BundlePath -Destination $testRoot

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

    & (Join-Path $PSScriptRoot 'install_vst3.ps1') -BundlePath $BundlePath -Destination $testRoot -Force

    $backup = Get-ChildItem -LiteralPath $testRoot -Directory -Filter 'Fmvst Piano.vst3.backup-*' |
        Select-Object -First 1
    if ($null -eq $backup) {
        throw 'Installer did not preserve the previous bundle during replacement.'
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
