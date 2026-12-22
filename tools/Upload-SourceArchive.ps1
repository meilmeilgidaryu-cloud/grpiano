#requires -Version 5.1
<#
.SYNOPSIS
  Splits the verified local source ZIP into Git text chunks and pushes them to grpiano.
.DESCRIPTION
  GitHub Actions reconstructs and verifies the exact ZIP, then extracts and builds it.
.EXAMPLE
  .\tools\Upload-SourceArchive.ps1 -ArchivePath "$HOME\Downloads\op1-main-avx2-optimized.zip" -Watch
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidateNotNullOrEmpty()]
    [string] $ArchivePath,

    [ValidatePattern('^[^/]+/[^/]+$')]
    [string] $Repository = 'meilmeilgidaryu-cloud/grpiano',

    [ValidateNotNullOrEmpty()]
    [string] $Branch = 'main',

    [switch] $Watch
)

$ErrorActionPreference = 'Stop'
$ExpectedSize = 100099
$ExpectedSha256 = '43f7529c4f560cbb64e6c5047fa7b826057617a5b4306676847b0781a5b81f3d'
$ChunkChars = 6000
$ExpectedParts = 23

function Invoke-Checked {
    param(
        [Parameter(Mandatory = $true)][string] $File,
        [Parameter(Mandatory = $true)][string[]] $Arguments,
        [string] $WorkingDirectory
    )
    if ($WorkingDirectory) { & $File -C $WorkingDirectory @Arguments }
    else { & $File @Arguments }
    if ($LASTEXITCODE -ne 0) {
        throw "Command failed ($LASTEXITCODE): $File $($Arguments -join ' ')"
    }
}

$resolvedArchive = (Resolve-Path -LiteralPath $ArchivePath).Path
$archiveBytes = [System.IO.File]::ReadAllBytes($resolvedArchive)
if ($archiveBytes.Length -ne $ExpectedSize) {
    throw "Unexpected archive size $($archiveBytes.Length); expected $ExpectedSize bytes."
}
$actualSha = (Get-FileHash -LiteralPath $resolvedArchive -Algorithm SHA256).Hash.ToLowerInvariant()
if ($actualSha -ne $ExpectedSha256) {
    throw "Archive SHA-256 mismatch: $actualSha"
}

Add-Type -AssemblyName System.IO.Compression
$memory = [System.IO.MemoryStream]::new($archiveBytes)
$zip = [System.IO.Compression.ZipArchive]::new($memory, [System.IO.Compression.ZipArchiveMode]::Read, $false)
try {
    $names = @($zip.Entries | ForEach-Object { $_.FullName })
    if ($names -notcontains 'op1-main/CMakeLists.txt') {
        throw 'ZIP does not contain expected op1-main/CMakeLists.txt project root.'
    }
    foreach ($name in $names) {
        if ($name.StartsWith('/') -or $name -match '(^|/)\.\.(/|$)' -or $name -match '^[A-Za-z]:') {
            throw "Unsafe ZIP entry: $name"
        }
    }
} finally {
    $zip.Dispose()
    $memory.Dispose()
}

$base64 = [Convert]::ToBase64String($archiveBytes)
$parts = [System.Collections.Generic.List[string]]::new()
for ($offset = 0; $offset -lt $base64.Length; $offset += $ChunkChars) {
    $count = [Math]::Min($ChunkChars, $base64.Length - $offset)
    $parts.Add($base64.Substring($offset, $count))
}
if ($parts.Count -ne $ExpectedParts) {
    throw "Chunk-count mismatch: generated $($parts.Count), expected $ExpectedParts."
}
if (($parts -join '') -cne $base64) {
    throw 'Internal chunk reconstruction check failed.'
}

if (-not (Get-Command gh -ErrorAction SilentlyContinue)) {
    throw 'GitHub CLI (gh) is required. Install it from https://cli.github.com/ and run gh auth login.'
}
if (-not (Get-Command git -ErrorAction SilentlyContinue)) {
    throw 'Git for Windows is required.'
}
Invoke-Checked -File 'gh' -Arguments @('auth','status','--hostname','github.com')
Invoke-Checked -File 'gh' -Arguments @('auth','setup-git')

$tempRoot = Join-Path ([IO.Path]::GetTempPath()) ("grpiano-source-upload-" + [guid]::NewGuid().ToString('N'))
try {
    Invoke-Checked -File 'gh' -Arguments @('repo','clone',$Repository,$tempRoot)
    Invoke-Checked -File 'git' -WorkingDirectory $tempRoot -Arguments @('checkout',$Branch)

    $partsDir = Join-Path $tempRoot 'incoming/source-archive.parts'
    if (Test-Path -LiteralPath $partsDir) {
        Remove-Item -LiteralPath $partsDir -Recurse -Force
    }
    New-Item -ItemType Directory -Force -Path $partsDir | Out-Null

    for ($i = 0; $i -lt $parts.Count; $i++) {
        $partPath = Join-Path $partsDir ('{0:D3}.b64' -f $i)
        [System.IO.File]::WriteAllText($partPath, $parts[$i], [System.Text.Encoding]::ASCII)
    }

    Invoke-Checked -File 'git' -WorkingDirectory $tempRoot -Arguments @('config','user.name','grpiano source uploader')
    Invoke-Checked -File 'git' -WorkingDirectory $tempRoot -Arguments @('config','user.email','grpiano-source-uploader@users.noreply.github.com')
    Invoke-Checked -File 'git' -WorkingDirectory $tempRoot -Arguments @('add','--','incoming/source-archive.parts')
    & git -C $tempRoot diff --cached --quiet
    if ($LASTEXITCODE -eq 0) { throw 'No changes detected; the same archive chunks may already be committed.' }
    if ($LASTEXITCODE -gt 1) { throw "git diff failed with exit code $LASTEXITCODE." }

    Invoke-Checked -File 'git' -WorkingDirectory $tempRoot -Arguments @('commit','-m','Upload verified source archive chunks')
    Invoke-Checked -File 'git' -WorkingDirectory $tempRoot -Arguments @('push','origin',$Branch)

    Write-Host "Archive uploaded: $ExpectedSize bytes; SHA-256 $actualSha; $($parts.Count) text chunks."
    Write-Host "Workflow: https://github.com/$Repository/actions/workflows/import-source.yml"

    if ($Watch) {
        $runId = & gh run list --repo $Repository --workflow import-source.yml --branch $Branch --limit 1 --json databaseId --jq '.[0].databaseId'
        if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($runId)) {
            throw 'Upload succeeded, but the Actions run could not be located.'
        }
        Invoke-Checked -File 'gh' -Arguments @('run','watch',$runId,'--repo',$Repository,'--exit-status')
    }
} finally {
    if (Test-Path -LiteralPath $tempRoot) { Remove-Item -LiteralPath $tempRoot -Recurse -Force }
}
