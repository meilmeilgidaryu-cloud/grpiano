# Third-party notices

## FxSound DfxDsp engine

- Upstream: https://github.com/fxsound2/fxsound-app
- Pinned revision: `7d854a228120aaa425f40215816bd79309d27cf9` (2026-12-28)
- License: GNU Affero General Public License v3.0 (AGPL-3.0)
- License text: [LICENSES/AGPL-3.0-FxSound.txt](LICENSES/AGPL-3.0-FxSound.txt)
- Build integration: CMake compiles the source lists in the upstream `dsp/DfxDsp.vcxproj` and `audiopassthru/audiopassthru.vcxproj` into static DSP and utility libraries and links them into the Windows standalone executable when `FMVST_ENABLE_FXSOUND_DSP=ON`.

Only the `DfxDsp` processing engine and the common utility objects it imports are linked. The `audiopassthru` static archive supplies registry, math, string and file helpers; its audio-routing classes are not instantiated or used. The FxSound JUCE user interface and its virtual audio driver / audio-pass-through routing are not used. Fmvst Piano processes its own stereo PCM output directly, before submitting the block to WinMM or WASAPI.

The upstream DSP source files retain their FxSound copyright and AGPL notices. Because the engine is linked into the standalone executable, distributors must review and comply with AGPL-3.0 obligations for the resulting combined distribution, including providing the corresponding source and license notices. This notice does not assign or assert a separate license for the original Fmvst Piano code or measurement data.
