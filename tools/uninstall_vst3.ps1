[CmdletBinding(SupportsShouldProcess = $true, ConfirmImpact = 'Medium')]
param(
    [string]$Destination = (Join-Path ([Environment]::GetFolderPath('CommonProgramFiles')) 'VST3')
)

$ErrorActionPreference = 'Stop'
$target = Join-Path ([IO.Path]::GetFullPath($Destination)) 'Fmvst Piano.vst3'

if (-not (Test-Path -LiteralPath $target)) {
    Write-Host "Fmvst Piano VST3 is not installed at: $target"
    exit 0
}

if ($PSCmdlet.ShouldProcess($target, 'Remove Fmvst Piano VST3')) {
    Remove-Item -LiteralPath $target -Recurse -Force
    Write-Host "Removed Fmvst Piano VST3 from: $target"
    Write-Host 'Restart or rescan VST3 plug-ins in your DAW.'
}
