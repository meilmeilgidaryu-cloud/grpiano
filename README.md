# grpiano — Fmvst Piano

Windows-first piano synthesizer project targeting Standalone and VST3, with AVX2/FMA3 optimization.

## Import the supplied source archive

The ZIP is imported through a deterministic text-chunk transport so that the binary bytes survive GitHub's text-file API.

1. Install Git for Windows and GitHub CLI: https://cli.github.com/
2. Sign in once: `gh auth login`
3. Run PowerShell from a clone of this repository:

```powershell
.\tools\Upload-SourceArchive.ps1 -ArchivePath "C:\path\to\op1-main-avx2-optimized.zip" -Watch
```

The uploader verifies the original archive's size and SHA-256, base64-encodes it, divides the text into 23 ordered chunks, and pushes those chunks to `incoming/source-archive.parts/`. The GitHub Actions workflow concatenates them in lexical filename order, decodes the original ZIP, verifies the same SHA-256 again, and safely extracts the `op1-main/` project.

### Alternative: upload the ZIP in the GitHub website

You can skip Git and GitHub CLI:
1. Open this repository on GitHub and choose **Add file → Upload files**.
2. Upload the original ZIP to the repository root, keeping a name that starts with `op1-main-avx2-optimized` and ends in `.zip`.
3. Commit the upload directly to `main`.

The same workflow verifies the exact size, SHA-256 and ZIP contents, removes the temporary ZIP from the working tree, imports the source, and continues with the Windows build. The uploaded ZIP remains in Git history, even after its removal from the latest tree.

Expected archive:
- Size: 100,099 bytes
- SHA-256: `43f7529c4f560cbb64e6c5047fa7b826057617a5b4306676847b0781a5b81f3d`
- Base64 transport: 23 chunks

## Windows validation

After the source import, the workflow installs Python measurement dependencies, runs the Python test suite, downloads and measures the pinned Meta Piano v1.0.1 bank, configures CMake for Windows x64 Release, builds the Standalone and VST3 targets, runs CTest and the Standalone renderer self-test, validates a demo WAV, runs the Steinberg VST3 validator and installer integration test, then packages both Windows deliverables. Build artifacts include the Standalone ZIP, VST3 ZIP (with installer/uninstaller scripts), measured parameter bank, audio smoke-test WAV, build manifest, SHA-256 checksums, and diagnostics.

The imported source also includes its own build workflow for subsequent development commits.

Actions: https://github.com/meilmeilgidaryu-cloud/grpiano/actions
