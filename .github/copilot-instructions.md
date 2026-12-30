# Instructions for GitHub Copilot

Before editing this repository, read and follow the root [AGENTS.md](../AGENTS.md). Its repository-scope, runner, piano-engine, real-time-audio, FxSound licensing, validation, and reporting requirements are mandatory.

In particular:
- Work only in `meilmeilgidaryu-cloud/grpiano`; external dependency repositories are read-only.
- Never use self-hosted runners or any runner label containing `g1`. Use GitHub-hosted `windows-2022` for Windows x64 builds.
- Keep the 128-voice XL / 256-state baseline; do not reduce polyphony or change model weights to hide performance problems.
- Keep allocations, blocking work, file I/O, network access, and UI operations out of the real-time audio path.
- Preserve FxSound AGPL-3.0 notices and the corresponding DSP source in standalone distributions.
- Do not report a build or hardware test as successful until its actual result has been checked.
