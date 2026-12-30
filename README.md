# Fmvst Piano

Windows-first measured piano instrument and synthesis engine.

The real-time synthesis core is highly optimised for **x86-64 AVX2 + FMA3** (8-wide float vectors, fused multiply-add resonators). SSE2 / NEON fallbacks remain available. CMake enables `-mavx2 -mfma` (or `/arch:AVX2`) by default.

Both Standalone and VST3 support **128 simultaneous voices**. Each independent voice uses the AVX2/FMA3 synthesis kernels, and a persistent worker pool distributes active voices across the audio thread plus up to three background workers. Worker completion order does not change the output mix: contributions are reduced in stable voice-index order.

## Current build targets

- **Windows x64 standalone desktop piano app** (native window, audio, MIDI input)
- **Windows x64 VST3 instrument** (Steinberg VST 3 SDK)
- Standalone WAV demo
- Engine, data-restore, installer, and VST3 validator checks

The standalone output stage can optionally integrate the pinned FxSound `DfxDsp` engine. Its controls open in a separate **FXSOUND DSP** window; the five effect controls are applied after piano rendering and before WinMM/WASAPI device submission. The enhancer can be disabled for a true dry bypass. FxSound's JUCE desktop UI and virtual audio driver are not included. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and [LICENSES/AGPL-3.0-FxSound.txt](LICENSES/AGPL-3.0-FxSound.txt) before redistributing a build with the integration enabled.

CLAP is not part of this project.

## Standalone Windows app

The standalone app runs without a DAW. It includes an on-screen 88-key keyboard, computer-keyboard playing, Windows MIDI input selection, a 0–100% sustain-depth slider for half-pedal, a soft-pedal toggle, and Brightness, Warmth, String Resonance, Room, and Output controls. The separate FxSound window provides Clarity (Fidelity), Ambience, Surround Sound, Dynamic Boost, Bass Boost, and an independent power/bypass switch. Those controls update the output DSP on the audio worker rather than calling into the DSP from the UI thread. Its audio row exposes WinMM, WASAPI Shared, and WASAPI Exclusive output paths. The WASAPI implementation uses an event-driven endpoint render client and converts the engine's PCM16 output to a format accepted by the selected 48 kHz stereo endpoint. Direct ASIO output is not enabled in the standalone: the UI explicitly reports that a separately licensed Steinberg SDK integration is required rather than falling back silently. The VST3 itself uses the device/driver selected by its host DAW, so ASIO can be used through an ASIO-capable host. WASAPI endpoint format and stream errors are recorded in `AudioDiagnostics.csv`; hardware validation on multiple physical endpoints remains a release gate. Runtime sound generation is strictly sample-free: no PCM sample playback, no wavetable oscillator, and no waveform bank.

Download the `fmvst-piano-standalone-windows` artifact from GitHub Actions, extract it, and launch `Fmvst Piano.exe`. No separate VST host is required. Choose the Windows default audio device before launching.

The standalone currently targets Windows x64. The CI runs its headless renderer self-test before packaging.

## Windows build

Requirements: Visual Studio 2022 C/C++ workload, CMake 3.25+, Git, and Python 3.8+ with NumPy and SoundFile (`python -m pip install numpy soundfile`). The first configure downloads the pinned Meta Piano v1.0.1 24-bit / 48 kHz WAV release and generates a compact measured parameter bank. On Windows standalone builds, CMake also fetches the pinned FxSound source and builds its DSP library when `FMVST_ENABLE_FXSOUND_DSP=ON` (the default). Keep network access available for these pinned source downloads. Use `-DFMVST_ENABLE_FXSOUND_DSP=OFF` to build the piano without the FxSound library.

```powershell
cmake -S . -B build -A x64 -DFMVST_BUILD_VST3=ON
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

The VST 3 SDK is fetched and pinned to a specific upstream commit. The Windows CI builds the instrument, runs the Steinberg VST3 validator, and uploads `fmvst-piano-windows-vst3` with an installer and uninstaller script. CI uses the GitHub-hosted `windows-2022` runner; no `g1` self-hosted runner is configured.

To install from the VST3 artifact, extract the ZIP and run PowerShell as Administrator in the extracted folder:

```powershell
powershell -ExecutionPolicy Bypass -File .\install_vst3.ps1
```

The installer copies `Fmvst Piano.vst3` to `%CommonProgramFiles%\VST3`. Use `-Force` to replace an existing installation; the previous bundle is kept as a timestamped backup. To uninstall:

```powershell
powershell -ExecutionPolicy Bypass -File .\uninstall_vst3.ps1
```

To build only the standalone demo without fetching the VST 3 SDK:

```powershell
cmake -S . -B build-demo -A x64 -DFMVST_BUILD_VST3=OFF
cmake --build build-demo --config Release --parallel
```

## Instrument controls and MIDI

The VST3 instrument accepts MIDI note-on/note-off for the measured 88-key range (MIDI notes 21–108); notes outside this range are ignored. Sustain pedal (CC64) and soft pedal (CC67) are mapped through VST3 MIDI mapping; corresponding host automation parameters are also available. Direct legacy CC events for all-sound-off (CC120) and all-notes-off (CC123) are handled when a host forwards them. Automatable controls are Brightness, Warmth, String Resonance, Room, Output, Sustain Pedal, and Soft Pedal. Parameter automation is applied at the event's sample offset, and the instrument saves/restores its parameter state.

The first VST3 milestone provides host parameter controls but does not yet include a custom graphical editor. A dedicated piano interface can be added after the plugin is loading and processing reliably in Windows hosts.

## Repository layout

- `src/engine`: measured piano voices, sympathetic resonance, tone controls
- `src/dsp`: effects and SIMD helpers
- `src/data/encoded`: compact, ordered Base64 archive chunks and manifest
- `vst3`: Windows VST3 wrapper
- `standalone`: native Windows desktop app
- `tests`: engine and data-restore smoke tests
- `tools`: VST3 install scripts, data restore, package, analysis, and WAV validation scripts

## Meta Piano measurement data

The synthesis model is calibrated from **Meta Piano v1.0.1**, a CC0 felt-damped upright piano measurement source. Its 352 stereo WAV masters cover all 88 keys (MIDI 21–108) and four velocity layers at 24-bit / 48 kHz. These WAVs are used only offline by the analysis tool to extract physical/acoustic parameters. They are never embedded as playback material in the instrument.

- `tools/generate_meta_piano_data.py` verifies the source release and measures all 352 WAVs at native 24-bit / 48 kHz stereo resolution. Each note/layer includes 128 partial slots, measured starting phase, 22 time positions for partial amplitude/frequency/stereo movement from the attack through long decay, per-partial natural decay T20 fits (converted to bounded exponential T60 estimates for pedal response), a 27-point full-note envelope, 10 time-varying residual-noise bands with per-band stereo balance, tuning/inharmonicity, and per-note excitation and stereo balance of 24 shared spectral-residual body modes.
- `src/engine/DataInterface.h` exposes the bank through `PianoModel`. It performs energy-preserving velocity-layer crossfades and time-curve interpolation without coupling the DSP to the archive layout.
- `MetaPianoMeasurements.json` is also emitted as a full, machine-readable per-key/per-velocity dataset, including each partial's primary/secondary phase, amplitude/frequency/stereo curves, noise-band amplitude and stereo curves, note envelope, residual-noise stereo position, soundboard-mode excitation/stereo balance, each note's detectable-partial coverage, per-partial decay-fit point counts and fit/fallback flags, and an RMS calibration factor for the additive sustain. This is the detailed measurement source for future analysis and model revisions.
- `src/engine/PianoVoice.h` follows the measured partial curves and initial phase during playback. The measurement bank now retains both primary and secondary unison phases, signed peak separation and the secondary/primary amplitude ratio, so the additive sustain recreates natural beating with a power-normalized companion oscillator. CC67 widens and strengthens that companion. Measured envelope, stereo-positioned noise bands and body layers are rendered alongside the partial bank; damper release adds three frequency-dependent decay groups.
- MIDI CC64 and the VST3 `Sustain Pedal` automation parameter are treated as continuous 0–127 / 0–100% half-pedal values. Released notes interpolate each partial's own measured decay time between closed and lifted states without resetting the current decay envelope; the 88 sympathetic strings follow the same continuous lift depth with a smoothed transition.
- **Pure synthesis only:** every note is generated from time zero to the end by additive partial oscillators, measured time-varying frequency/phase/amplitude parameters, noise-band excitation, 24-mode resonant-body filters, and 88 sympathetic-string resonators. There is no sample playback, no PCM waveform bank, no multisample oscillator and no wavetable. The first transient is synthesized from the measured attack envelope and noise/partial excitation curves; it is not copied from a source waveform. Per-note sustain gain and stereo balance are measurement-derived model parameters, not audio data.
- CMake generates `MetaPianoData.h` in the build directory. The original WAV archive is an offline measurement input only; the generated output contains acoustic parameters, not waveform samples.
- The generated parameter header is compiled into the instrument binary. Engine preparation touches all 352 key/velocity profiles up front so the numeric model data is resident before playback. At note-on, the key/velocity profile is interpolated and copied into that voice; audio rendering then uses only its in-memory scalar curves and synthesizer states. There is no runtime audio-file I/O, streaming, sample lookup or waveform-table playback.
- The 24 body poles are selected from the aggregate mid-register spectral residual. Their decay constants are seeded from note-tail measurements, while each key/velocity layer contributes its own measured mode excitation and left/right balance from the residual spectrum. These are synthesis-model estimates, not isolated laboratory measurements of soundboard impulse responses.
- The 88 sympathetic resonators cover the complete MIDI 21–108 keyboard and use measured key tuning, stiffness and note-tail estimates. Sustain-pedal opening/closure now ramps resonator damping and coupling with a 12 ms time constant; key-dependent coupling is precomputed at engine preparation so pedal events do not trigger large measurement-table interpolation on the audio thread. PianoVoice damper release uses precomputed per-partial exponential steps, so the 128 partials and PCM attack share the same sample-accurate decay without repeated per-sample exponential calls.
- The SFZ reference uses an 800 ms note-off fade below MIDI 90 and undamped one-shot playback from MIDI 90 upward. The source does not provide separate key-release, damper-noise, or pedal-transition recordings, so those actions remain modeled rather than falsely labelled as directly measured recordings.

To prepare the bank manually (for an offline build), download the `meta-open-sound-meta-piano-wav.zip` asset from the `meta-piano-v1.0.1` release, then run:

```powershell
python -m pip install numpy soundfile
python tools/generate_meta_piano_data.py --input .\meta-open-sound-meta-piano-wav.zip --output .\build\generated-data\MetaPianoData.h --report .\build\generated-data\MetaPianoData.provenance.json --measurements .\build\generated-data\MetaPianoMeasurements.json
```

The Windows CI performs this generation from the pinned source release before building the standalone and VST3 targets and uploads the generated measured parameter bank separately.

## Licensing note

The VST 3 SDK is provided under the MIT license by Steinberg. The original Fmvst-Piano source/data license still needs confirmation before redistribution. Keep the original attribution and license notices with the project.
