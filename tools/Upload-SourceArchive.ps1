#requires -Version 5.1
<#
.SYNOPSIS
  Uploads the original piano source ZIP to grpiano and starts its GitHub Actions import/build pipeline.

.EXAMPLE
  .\Upload-SourceArchive.ps1 -ArchivePath "$HOME\Downloads\op1-main-avx2-optimized.zip" -Watch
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
$expectedSize = 100099
$expectedSha256 = '43f7529c4f560cbb64e6c5047fa7b826057617a5b4306676847b0781a5b81f3d'

function Invoke-Checked {
    param(
        [Parameter(Mandatory = $true)][string] $File,
        [Parameter(Mandatory = $true)][string[]] $Arguments,
        [string] $WorkingDirectory
    )
    if ($WorkingDirectory) {
        & $File -C $WorkingDirectory @Arguments
    } else {
        & $File @Arguments
    }
    if ($LASTEXITCODE -ne 0) {
        throw "Command failed ($LASTEXITCODE): $File $($Arguments -join ' ')"
    }
}

$resolvedArchive = (Resolve-Path -LiteralPath $ArchivePath).Path
$file = Get-Item -LiteralPath $resolvedArchive
if ($file.Length -ne $expectedSize) {
    throw "Unexpected archive size $($file.Length); expected $expectedSize bytes. Do not upload a different archive."
}
$actualSha = (Get-FileHash -LiteralPath $resolvedArchive -Algorithm SHA256).Hash.ToLowerInvariant()
if ($actualSha -ne $expectedSha256) {
    throw "Archive SHA-256 mismatch: $actualSha"
}

Add-Type -AssemblyName System.IO.Compression.FileSystem
$zip = [System.IO.Compression.ZipFile]::OpenRead($resolvedArchive)
try {
    $names = @($zip.Entries | ForEach-Object { $_.FullName })
    if ($names -notcontains 'op1-main/CMakeLists.txt') {
        throw 'The ZIP does not contain the expected op1-main/CMakeLists.txt project root.'
    }
    foreach ($name in $names) {
        if ($name.StartsWith('/') -or $name -match '(^|/)\.\.(/|$)' -or $name -match '^[A-Za-z]:') {
            throw "Unsafe ZIP path: $name"
        }
    }
} finally {
    $zip.Dispose()
}

if (-not (Get-Command gh -ErrorAction SilentlyContinue)) {
    throw 'GitHub CLI (gh) is required. Install it from https://cli.github.com/ and sign in with: gh auth login'
}
if (-not (Get-Command git -ErrorAction SilentlyContinue)) {
    throw 'Git is required. Install Git for Windows and retry.'
}

Write-Host "Checking GitHub authentication..."
Invoke-Checked -File 'gh' -Arguments @('auth', 'status', '--hostname', 'github.com')
Invoke-Checked -File 'gh' -Arguments @('auth', 'setup-git')

$tempRoot = Join-Path ([IO.Path]::GetTempPath()) ("grpiano-source-upload-" + [guid]::NewGuid().ToString('N'))
try {
    Write-Host "Cloning $Repository..."
    Invoke-Checked -File 'gh' -Arguments @('repo', 'clone', $Repository, $tempRoot)

    Invoke-Checked -File 'git' -WorkingDirectory $tempRoot -Arguments @('checkout', $Branch)

    $incoming = Join-Path $tempRoot 'incoming'
    New-Item -ItemType Directory -Force -Path $incoming | Out-Null
    $destination = Join-Path $incoming 'source-archive.zip'
    Copy-Item -LiteralPath $resolvedArchive -Destination $destination -Force

    Invoke-Checked -File 'git' -WorkingDirectory $tempRoot -Arguments @('add', '--', 'incoming/source-archive.zip')

    & git -C $tempRoot diff --cached --quiet
    if ($LASTEXITCODE -eq 0) {
        throw 'The same source archive is already committed on this branch; no new upload was made.'
    }
    if ($LASTEXITCODE -gt 1) {
        throw "git diff failed with exit code $LASTEXITCODE."
    }

    Invoke-Checked -File 'git' -WorkingDirectory $tempRoot -Arguments @('commit', '-m', 'Upload optimized piano source archive')
    Invoke-Checked -File 'git' -WorkingDirectory $tempRoot -Arguments @('push', 'origin', $Branch)

    Write-Host ''
    Write-Host 'Source archive pushed successfully.'
    Write-Host "Repository: https://github.com/$Repository"
    Write-Host "Actions: https://github.com/$Repository/actions/workflows/import-source.yml"
    Write-Host "Archive SHA-256: $actualSha"

    if ($Watch) {
        $runId = & gh run list --repo $Repository --workflow import-source.yml --branch $Branch --limit 1 --json databaseId --jq '.[0].databaseId'
        if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($runId)) {
            throw 'The upload was pushed, but the import workflow run could not be located.'
        }
        Invoke-Checked -File 'gh' -Arguments @('run', 'watch', $runId, '--repo', $Repository, '--exit-status')
    } else {
        Write-Host 'Use -Watch to follow the import and Windows build from this terminal.'
    }
} finally {
    if (Test-Path -LiteralPath $tempRoot) {
        Remove-Item -LiteralPath $tempRoot -Recurse -Force
    }
}
