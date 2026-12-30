# Repository AI and developer instructions

These instructions apply to every AI coding agent and human contributor working in this repository.

## 1. Repository scope

- Make all code, documentation, issue, pull-request, commit, release, and workflow changes only in `meilmeilgidaryu-cloud/grpiano`.
- Do not write to, push to, or create branches in any other repository.
- External repositories may be inspected or fetched only when needed for an explicitly requested dependency. Treat them as read-only; pin the exact revision and record its license and source.
- Do not modify host-machine settings, install system-wide drivers, or make changes outside the checked-out repository unless the user explicitly asks.

## 2. CI runner policy — mandatory

- Never use a self-hosted runner. In particular, never configure `runs-on: [self-hosted, g1]`, `runs-on: [g1]`, or any runner label containing `g1`.
- Use GitHub-hosted runners. Windows x64 build, packaging, and audio-engine validation must use `windows-2022`.
- Do not introduce a custom runner label or silently move a job to a self-hosted runner.
- Keep the runner-policy test in `tests/test_repository_agent_policy.py` passing whenever workflow files change.

## 3. Piano engine and performance baseline

- The XL / 256-state piano model is the mandatory primary model and optimization baseline.
- Preserve the model weights, measured parameter data, voice architecture, and numerical behavior unless the user explicitly requests a change.
- Keep 128 simultaneous voices as the required performance target. Do not lower polyphony or switch to a smaller model as a CPU workaround.
- Retain AVX2/FMA3 optimization and multicore voice rendering. Diagnose real-time failures at the audio/output stage before attributing them to CPU capacity.
- For performance changes, compare serial/parallel PCM output and preserve exact numerical parity where the existing tests require it. Record benchmark CSVs and p95/p99 timing evidence; do not claim a performance improvement without measurements.

## 4. Real-time audio safety

- Keep disk/network access, file logging, UI work, blocking waits, and unbounded allocations out of the real-time audio processing path.
- Avoid locks in the audio callback/worker hot path unless the existing architecture explicitly requires and bounds them.
- Initialize DSP resources and scratch buffers before streaming starts. Apply UI changes at an audio-thread-safe boundary; do not mutate a live DSP object concurrently from the UI.
- Preserve a reliable dry/bypass path. If an optional output DSP fails, the piano must remain usable without that effect.
- Keep audio diagnostics honest: distinguish measured callback/refill timing from hardware underrun counters, and label pre-device captures accurately.

## 5. FxSound integration and licensing

- The current integration uses the upstream FxSound `DfxDsp` engine only. Do not add FxSound's virtual audio driver or JUCE desktop application to this instrument unless explicitly requested.
- Keep the upstream revision pinned in CMake and keep `THIRD_PARTY_NOTICES.md`, the original license text, and the corresponding source available with binary distributions.
- FxSound's DfxDsp sources are licensed under AGPL-3.0. Do not remove or replace upstream copyright/license notices, and do not describe the resulting combined distribution as permissively licensed.
- Any dependency revision or licensing change must be documented and checked before packaging.

## 6. Required validation and reporting

- Run the Python unit tests, CMake configure/build, CTest, standalone self-test, and relevant Windows packaging/validator steps before calling a build complete.
- Exercise the 128-voice path and release tail in performance checks. Test WinMM and WASAPI paths on physical devices before claiming hardware validation.
- State exactly which checks passed, failed, or remain unverified. A successful compile is not proof of stable audio on a physical device.
- Do not claim a release artifact exists unless the workflow uploaded it and its artifact is verified.
- Prefer small, reviewable commits in this repository. Never bypass a failing test by weakening the test or lowering the required performance baseline.
