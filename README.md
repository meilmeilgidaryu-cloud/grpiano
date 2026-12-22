# grpiano — Fmvst Piano

Windows-first piano synthesizer project targeting Standalone and VST3, with AVX2/FMA3 optimization.

## Import the supplied source archive

The repository includes a one-command Windows uploader and an automatic import/build workflow.

1. Install Git for Windows and GitHub CLI: https://cli.github.com/
2. Sign in once: `gh auth login`
3. Download or clone this repository, then run PowerShell:

```powershell
.\tools\Upload-SourceArchive.ps1 -ArchivePath "C:\path\to\op1-main-avx2-optimized.zip" -Watch
```

The script verifies the archive's expected size and SHA-256, pushes it to `incoming/source-archive.zip`, and can follow the GitHub Actions run. The workflow verifies the ZIP again, safely extracts the `op1-main/` project into the repository root, commits the imported source, then runs Windows x64 tests and builds.

The expected archive is 100,099 bytes with SHA-256:

`43f7529c4f560cbb64e6c5047fa7b826057617a5b4306676847b0781a5b81f3d`

## CI

- GitHub Actions workflow: `.github/workflows/import-source.yml`
- The imported project's `.github/workflows/build.yml` handles subsequent pushes and pull requests.
- Build and validation status is authoritative only after the Actions run completes.
