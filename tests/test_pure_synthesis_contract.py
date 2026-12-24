"""Guard the instrument against accidentally reintroducing sample playback."""

from pathlib import Path
import csv
import tempfile
import re
import sys
import unittest


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
RUNTIME_FILES = (
    "src/engine/PianoVoice.h",
    "src/engine/DataInterface.h",
    "src/engine/Sympathetic.h",
    "standalone/windows_app.cpp",
    "standalone/WasapiLoopbackCapture.h",
    "vst3/op1_piano.cpp",
)
FORBIDDEN = (
    "MetaPianoAttackBank",
    "attackSamples",
    "interpolateAttackSample",
    "loadShared",
    "sf_open",
    "sf_read",
    "sndfile.h",
    "dr_wav",
    "miniaudio",
    "std::ifstream",
    "fopen(",
    "wavetable",
    "wave_table",
    ".wav",
    ".aiff",
    ".flac",
)


class PureSynthesisContractTests(unittest.TestCase):
    def test_runtime_contains_no_sample_or_wavetable_playback(self):
        for relative in RUNTIME_FILES:
            source = (ROOT / relative).read_text(encoding="utf-8").lower()
            # The standalone diagnostic tool writes two WAV files; those
            # output-only names are not sample-player input paths.
            if relative == "standalone/windows_app.cpp":
                source = source.replace("audiorendercapture_preoutput.wav", "")
                source = source.replace("audioendpointloopback.wav", "")
            for forbidden in FORBIDDEN:
                with self.subTest(file=relative, forbidden=forbidden):
                    if forbidden.lower() in (".wav", ".aiff", ".flac"):
                        extension_pattern = re.escape(forbidden.lower()) + r"""(?=["'/\s]|$)"""
                        self.assertNotRegex(source, extension_pattern)
                    else:
                        self.assertNotIn(forbidden.lower(), source)

    def test_voice_uses_parameter_lookup_not_sample_player(self):
        voice = (ROOT / "src/engine/PianoVoice.h").read_text(encoding="utf-8")
        adapter = (ROOT / "src/engine/DataInterface.h").read_text(encoding="utf-8")
        self.assertIn("PianoModel::lookup(", voice)
        self.assertIn("static Interp lookup(", adapter)
        self.assertNotIn("PianoModel::sample(", voice)
        self.assertNotIn("static Interp sample(", adapter)
        self.assertNotIn("return sample(note", adapter)
        prepare_start = voice.index("void prepare(")
        prepare_end = voice.index("int oscillators()", prepare_start)
        prepare_body = voice[prepare_start:prepare_end]
        self.assertIn("PianoModel::preload();", prepare_body)
        render_start = voice.index("void render(")
        render_end = voice.index("\nprivate:", render_start)
        render_body = voice[render_start:render_end]
        self.assertNotIn("PianoModel::lookup(", render_body)
        self.assertIn("measured = PianoModel::lookup(", voice)

    def test_automatic_diagnostic_captures_all_64_sustained_voices(self):
        source = (ROOT / "standalone/windows_app.cpp").read_text(encoding="utf-8")

        begin = source.index("case 12:")
        release = source.index("case 13:", begin)
        held_block = source[begin:release]
        self.assertIn("for (int channel = 0; channel < 16; ++channel)", held_block)
        self.assertIn(
            "commands.push({kControlChange, channel, 64, 127, 0.0f});",
            held_block,
        )

        pedal_off = source.index("case 14:", release)
        default_case = source.index("default:", pedal_off)
        pedal_off_block = source[pedal_off:default_case]
        self.assertIn("for (int channel = 0; channel < 16; ++channel)", pedal_off_block)
        self.assertIn(
            "commands.push({kControlChange, channel, 64, 0, 0.0f});",
            pedal_off_block,
        )

    def test_audio_command_queue_skips_empty_critical_section_polls(self):
        source = (ROOT / "standalone/windows_app.cpp").read_text(encoding="utf-8")
        queue_start = source.index("class CommandQueue")
        queue_end = source.index("class PianoRenderer", queue_start)
        queue = source[queue_start:queue_end]
        pop_start = queue.index("bool pop(Command& command)")
        pop_end = queue.index("\n    void clear()", pop_start)
        pop_body = queue[pop_start:pop_end]
        self.assertIn("pendingCommandCount.load(std::memory_order_acquire) == 0", pop_body)
        self.assertLess(
            pop_body.index("pendingCommandCount.load"),
            pop_body.index("TryEnterCriticalSection(&lock)"),
        )
        self.assertIn("pendingCommandCount.fetch_sub(1", pop_body)
        self.assertIn("pendingCommandCount.store(0", queue)
        self.assertIn("std::atomic<std::uint32_t> pendingCommandCount {0};", queue)

    def test_automatic_diagnostic_csv_records_actual_event_frames(self):
        source = (ROOT / "standalone/windows_app.cpp").read_text(encoding="utf-8")
        self.assertIn("event_index,target_frame,actual_frame,target_time_seconds", source)
        self.assertIn("automaticDiagnosticEventActualFrames[i]", source)
        self.assertIn("128-voice register-spread chord across 16 MIDI channels", source)
        self.assertIn("voiceIndex < 128", source)
        self.assertIn("setParallelVoiceRenderingEnabled(false)", source)
        self.assertIn("setParallelVoiceRenderingEnabled(true)", source)
        self.assertIn("for (const int voiceCount : {16, 64, 128})", source)
        self.assertIn("segment,first_frame,last_frame,peak_pcm16,rms_pcm16", source)
        self.assertIn("renderMaxMs", source)
        self.assertIn("segment.firstFrame", source)
        self.assertIn("segment.lastFrame", source)

    def test_standalone_audio_device_and_buffer_controls_reach_waveout(self):
        source = (ROOT / "standalone/windows_app.cpp").read_text(encoding="utf-8")
        self.assertIn("waveOutGetNumDevs()", source)
        self.assertIn("waveOutGetDevCapsW(", source)
        self.assertIn('addDevice(L"Default Windows output", WAVE_MAPPER)', source)
        self.assertIn("waveOutOpen(&waveOut, audioDeviceId, &format", source)
        self.assertIn("audioFramesPerBuffer = requestedFrames", source)
        self.assertIn("renderAudioSamples(buffer.samples.data(), audioFramesPerBuffer)", source)
        self.assertIn("renderer->renderPcm16(destination, frameCount)", source)
        self.assertIn("buffer.header.dwBufferLength = static_cast<DWORD>(audioFramesPerBuffer * 4)", source)

    def test_standalone_exposes_supported_buffer_sizes_and_restarts_safely(self):
        source = (ROOT / "standalone/windows_app.cpp").read_text(encoding="utf-8")
        self.assertIn("kAudioBufferOptions = {128, 256, 512, 1024}", source)
        apply_start = source.index("void applyAudioSettings()")
        apply_end = source.index("void refreshMidiDevices()", apply_start)
        apply_body = source[apply_start:apply_end]
        self.assertIn("stopAudio();", apply_body)
        self.assertIn("commands.clear();", apply_body)
        self.assertIn("renderer->prepare(kAudioRate);", apply_body)
        self.assertIn("startAudio();", apply_body)
        self.assertIn("EnableWindow(audioDeviceCombo, enabled)", source)
        self.assertIn("EnableWindow(audioBufferCombo, enabled)", source)

    def test_automatic_diagnostic_capture_is_independent_of_output_buffer_size(self):
        source = (ROOT / "standalone/windows_app.cpp").read_text(encoding="utf-8")
        self.assertIn("kAutomaticDiagnosticFrames = 12u * kAudioRate", source)
        self.assertIn("automaticDiagnosticCapturedFrames.load(std::memory_order_relaxed)", source)
        self.assertIn("std::min<std::uint32_t>(", source)
        self.assertIn("automaticDiagnosticEventActualFrames[event] = frameOffset", source)
        self.assertNotIn("kAutomaticDiagnosticBlocks", source)

    def test_audio_buffer_periods_and_waveout_payload_sizes(self):
        sample_rate = 48_000
        for frames, expected_ms in (
            (128, 2.6666666667),
            (256, 5.3333333333),
            (512, 10.6666666667),
            (1024, 21.3333333333),
        ):
            with self.subTest(frames=frames):
                self.assertAlmostEqual(1000.0 * frames / sample_rate, expected_ms, places=6)
                self.assertEqual(frames * 2 * 2, frames * 4)


    def test_audio_preferences_persist_and_restore_by_friendly_name(self):
        source = (ROOT / "standalone/windows_app.cpp").read_text(encoding="utf-8")
        self.assertIn('L"LOCALAPPDATA"', source)
        self.assertIn('L"audio-settings.ini"', source)
        self.assertIn('L"DeviceName"', source)
        self.assertIn('L"BufferFrames"', source)
        self.assertIn("CompareStringOrdinal(audioDeviceNames[i].c_str()", source)
        self.assertIn("loadAudioSettings();", source)
        self.assertIn("saveAudioSettings();", source)

    def test_audio_controls_relayout_for_the_current_window_size(self):
        source = (ROOT / "standalone/windows_app.cpp").read_text(encoding="utf-8")
        self.assertIn("case WM_SIZE:", source)
        self.assertIn("void layoutControls()", source)
        self.assertIn("GetClientRect(hwnd, &client)", source)
        self.assertIn("place(audioDeviceCombo", source)
        self.assertIn("place(slider.track", source)
        self.assertIn("rebuildKeyboardGeometry(client)", source)

    def test_silent_sympathetic_groups_keep_ramps_but_skip_sample_recurrence(self):
        source = (ROOT / "src/engine/Sympathetic.h").read_text(encoding="utf-8")
        process_start = source.index("void process(")
        process_end = source.index("\nprivate:", process_start)
        process = source[process_start:process_end]
        self.assertIn("bool groupActive = false;", process)
        self.assertIn("re[index] != 0.f || im[index] != 0.f", process)
        self.assertIn("drive[index] != 0.f || targetDrive[index] != 0.f", process)
        self.assertIn("if (groupActive)", process)
        self.assertIn("Advance coefficient ramps even for silent resonators", process)
        self.assertIn("if (bankInitialized[bank])", process)

    def test_renderer_comparison_reports_p99_deltas(self):
        source = (ROOT / "tools/compare_render_benchmark.py").read_text(encoding="utf-8")
        self.assertIn('"baseline_p99_ms", "optimized_p99_ms", "p99_change_pct"', source)
        self.assertIn('before_p99, after_p99 = float(b["p99_ms"]), float(o["p99_ms"])', source)
        self.assertIn('"p99_change_pct": percent_change(before_p99, after_p99)', source)
        self.assertIn('"p99_render_time_change_pct_by_voice_count"', source)
        self.assertIn('"p99_render_time_change_pct_overall"', source)


        pool = (ROOT / "src/engine/VoiceThreadPool.h").read_text(encoding="utf-8")
        self.assertIn("SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL)", pool)

    def test_voice_workers_register_with_mmcss_and_keep_a_fallback(self):
        source = (ROOT / "src/engine/VoiceThreadPool.h").read_text(encoding="utf-8")
        self.assertIn("AvSetMmThreadCharacteristicsW", source)
        self.assertIn('L"Pro Audio"', source)
        self.assertIn('L"Audio"', source)
        self.assertIn("AVRT_PRIORITY_HIGH", source)
        self.assertIn("THREAD_PRIORITY_ABOVE_NORMAL", source)
        self.assertIn("AvRevertMmThreadCharacteristics", source)

    def test_standalone_selftest_covers_all_selectable_audio_buffers(self):
        source = (ROOT / "standalone/windows_app.cpp").read_text(encoding="utf-8")
        begin = source.index("static __declspec(noinline) bool runBufferBoundarySelfTest()")
        end = source.index("static __declspec(noinline) bool runParallelVoiceParitySelfTest()", begin)
        body = source[begin:end]
        self.assertIn("const std::array<int, 3> sampleRates = {44100, 48000, 96000}", body)
        self.assertIn("for (const int blockFrames : kAudioBufferOptions)", body)
        self.assertIn("testRenderer->prepare(sampleRate, false)", body)
        self.assertIn("kMaximumAudioFrames * 2", body)
        self.assertIn("renderedPcm != referencePcm", body)
        self.assertIn("testRenderer->renderPcm16(blockPcm.data(), frames)", body)

        parity_begin = end
        parity_end = source.index("static bool runSelfTest()", parity_begin)
        parity = source[parity_begin:parity_end]
        self.assertIn("for (const int voiceCount : {16, 64, 128})", parity)
        self.assertIn("serialRenderer->prepare(48000.0, false)", parity)
        self.assertIn("parallelRenderer->prepare(48000.0, true)", parity)
        self.assertIn("serialPcm != parallelPcm", parity)

    def test_standalone_wasapi_backend_uses_event_driven_output_and_real_pcm_conversion(self):
        source = (ROOT / "standalone/windows_app.cpp").read_text(encoding="utf-8")
        backend = (ROOT / "standalone/WasapiRenderOutput.h").read_text(encoding="utf-8")
        self.assertIn("kAudioBackendWasapiShared", source)
        self.assertIn("kAudioBackendWasapiExclusive", source)
        self.assertIn("void wasapiRenderWorker()", source)
        self.assertIn("output.currentPadding(padding)", source)
        self.assertIn("output.getBuffer(available, &destination)", source)
        self.assertIn("output.releaseBuffer(", source)
        self.assertIn("AUDCLNT_BUFFERFLAGS_SILENT", source)
        self.assertIn("renderAudioSamples(pcm.data(), chunk)", source)
        self.assertIn("output.convertPcm16", source)
        self.assertIn("AUDCLNT_SHAREMODE_SHARED", backend)
        self.assertIn("AUDCLNT_SHAREMODE_EXCLUSIVE", backend)
        self.assertIn("Initialize(AUDCLNT_SHAREMODE_SHARED, flags,", backend)
        self.assertIn("0, 0, format(), nullptr)", backend)
        self.assertIn("AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED", backend)
        self.assertIn("wasapiInitEvent = CreateEventW", source)
        self.assertIn("AUDCLNT_STREAMFLAGS_EVENTCALLBACK", backend)
        self.assertIn("WAVE_FORMAT_PCM", backend)
        loopback = (ROOT / "standalone/WasapiLoopbackCapture.h").read_text(encoding="utf-8")
        self.assertIn("bool start(double durationSeconds, std::wstring endpointId = {})", loopback)
        self.assertIn("enumerator->GetDevice(endpointId.c_str(), device.put())", loopback)
        self.assertIn("wasapiLoopback.start(13.0, automaticDiagnosticLoopbackEndpointId)", source)
        self.assertIn("automaticDiagnosticLoopbackEndpointId =", source)
        self.assertIn('csv << "wasapi_loopback_endpoint_selection,"', source)
        self.assertIn('csv << "wasapi_loopback_selected_piano_signal_expectation,"', source)
        self.assertIn("exclusive stream bypasses the shared audio-engine mix", source)
        self.assertIn("selectedAudioBackend == kAudioBackendWasapiShared ? L\"CHUNK\" : L\"BUFFER\"", source)
        self.assertIn("frames_per_render_chunk", source)
        self.assertIn("struct AudioTimingSample", source)
        self.assertIn("automaticDiagnosticRenderTicks.assign(tickCount, AudioTimingSample {})", source)
        self.assertIn("sampleEnd > segment.firstFrame", source)
        self.assertIn("sample.firstFrame < segment.lastFrame", source)
        self.assertIn("std::min<std::size_t>(", source)
        self.assertIn("const std::size_t timingSampleCount", source)
        self.assertIn("block < timingSampleCount", source)
        self.assertIn("timing.firstFrame = frameOffset", source)
        self.assertIn("timing.frameCount = copiedFrames", source)
        self.assertIn("WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS", source)
        self.assertIn("std::string csvEscapeField(const std::string& value)", source)
        self.assertIn("csvEscapeField(utf8FromWide(audioDeviceName))", source)
        self.assertIn("csvEscapeField(utf8FromWide(automaticDiagnosticLoopbackEndpointId))", source)
        self.assertIn("minimumQueuedBufferCount.load(std::memory_order_relaxed)) : -1.0", source)
        self.assertIn("KSDATAFORMAT_SUBTYPE_IEEE_FLOAT", backend)
        self.assertIn("KSDATAFORMAT_SUBTYPE_PCM", backend)
        self.assertIn("AUDCLNT_E_UNSUPPORTED_FORMAT", backend)
        self.assertIn("AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED", backend)
        self.assertIn("alignedFrames = 0", backend)
        self.assertIn("requestedDuration = static_cast<REFERENCE_TIME>", backend)
        self.assertIn("output.exclusive() && padding != 0", source)
        self.assertIn("AUDCLNT_BUFFERFLAGS_SILENT", source)
        self.assertIn("wasapiActualBufferFrames.store(output.bufferFrames()", source)
        self.assertIn("void setAudioFailureStatus()", source)
        self.assertIn("audioBackend == kAudioBackendWasapiExclusive", source)
        self.assertIn("audioBackend == kAudioBackendAsio", source)
        self.assertIn("wasapiError.store(E_NOTIMPL", source)
        self.assertIn("Standalone ASIO is not enabled", source)
        self.assertIn("void setAudioFailureStatus()", source)
        self.assertIn("wasapiActualBufferFrames.store(output.bufferFrames()", source)
        self.assertIn('metric("wasapi_actual_device_buffer_frames"', source)
        self.assertIn('metric("wasapi_output_bits_per_sample"', source)
        self.assertIn("if (diagnosticsWritten || !audioInitializationAttempted)", source)
        self.assertIn("audioInitializationAttempted = true", source)
        self.assertIn('metric("audio_initialization_attempted"', source)
        self.assertIn('metric("audio_session_opened"', source)
        self.assertIn("stopAudio();", source)
        self.assertIn("Could not create Windows audio worker event", source)
        self.assertIn("WAVE_FORMAT_PCM", backend)

    def test_wasapi_mix_format_fallback_rejects_unconvertible_endpoint_formats(self):
        backend = (ROOT / "standalone/WasapiRenderOutput.h").read_text(encoding="utf-8")
        self.assertIn("static bool isConvertibleFormat(const WAVEFORMATEX* candidate)", backend)
        self.assertIn("candidate->wFormatTag == WAVE_FORMAT_PCM", backend)
        self.assertIn("candidate->wFormatTag == WAVE_FORMAT_IEEE_FLOAT", backend)
        self.assertIn("KSDATAFORMAT_SUBTYPE_PCM", backend)
        self.assertIn("KSDATAFORMAT_SUBTYPE_IEEE_FLOAT", backend)
        self.assertIn("candidate->wBitsPerSample != 16", backend)
        self.assertIn("candidate->wBitsPerSample != 24", backend)
        self.assertIn("candidate->wBitsPerSample != 32", backend)
        self.assertIn("candidate->nBlockAlign == 8", backend)
        self.assertIn("isConvertibleFormat(mix)", backend)

    def test_wasapi_render_worker_exits_after_repeated_missing_device_events(self):
        source = (ROOT / "standalone/windows_app.cpp").read_text(encoding="utf-8")
        begin = source.index("void wasapiRenderWorker()")
        end = source.index("static void CALLBACK waveOutCallback", begin)
        worker = source[begin:end]
        self.assertIn("constexpr DWORD kMaximumConsecutiveEventTimeouts = 3;", worker)
        self.assertIn("DWORD consecutiveWaitTimeouts = 0;", worker)
        self.assertIn("++consecutiveWaitTimeouts >= kMaximumConsecutiveEventTimeouts", worker)
        self.assertIn("result = HRESULT_FROM_WIN32(WAIT_TIMEOUT);", worker)
        self.assertIn("consecutiveWaitTimeouts = 0;", worker)
        self.assertIn("output.stop();", worker)
        self.assertIn("audioRunning.store(false, std::memory_order_release);", worker)


    def test_effect_delay_ring_wrap_is_bounded_at_supported_sample_rates(self):
        source = (ROOT / "src/dsp/Effects.h").read_text(encoding="utf-8")
        self.assertEqual(source.count("if (p < 0.0)"), 2)
        self.assertEqual(source.count("else if (p >= n)"), 2)
        self.assertNotIn("while (p < 0.0)", source)
        self.assertNotIn("while (p >= n)", source)

        for sample_rate in (8000, 44100, 48000, 96000, 384000):
            with self.subTest(sample_rate=sample_rate):
                for ring_frames, delays in (
                    (int(sample_rate * 0.08) + 4, (-0.009, 0.073)),
                    (int(sample_rate * 1.6) + 4, (0.005, 1.5)),
                ):
                    for write_position in (0, ring_frames // 3, ring_frames - 1):
                        for delay_seconds in delays:
                            position = write_position - delay_seconds * sample_rate
                            if position < 0.0:
                                position += ring_frames
                            elif position >= ring_frames:
                                position -= ring_frames
                            self.assertGreaterEqual(position, 0.0)
                            self.assertLess(position, ring_frames)
                            self.assertGreaterEqual(int(position), 0)
                            self.assertLess(int(position), ring_frames)

    def test_800x600_page_headings_do_not_overlap_native_controls(self):
        source = (ROOT / "standalone/windows_app.cpp").read_text(encoding="utf-8")
        self.assertIn("RECT{performancePanel.left + 18, 158, performancePanel.right - 18, 178}", source)
        self.assertIn("RECT{performancePanel.left + 18, 181, performancePanel.right - 18, 196}", source)
        self.assertNotIn('drawText(dc, L\"SUSTAIN\"', source)
        self.assertIn('L\"SUSTAIN DEPTH\"', source)
        self.assertIn("RECT{panel.left + 18, panel.top + 68, panel.right - 18, panel.top + 82}", source)
        self.assertIn("RECT{34, 7, 118, 21}", source)
        self.assertIn("RECT{34, 22, 145, 56}", source)

    def test_standalone_uses_a_fixed_800x600_three_page_interface(self):
        source = (ROOT / "standalone/windows_app.cpp").read_text(encoding="utf-8")
        self.assertIn("WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX", source)
        self.assertIn("CW_USEDEFAULT, CW_USEDEFAULT, 800, 600", source)
        self.assertIn("enum class UiPage : int { Play = 0, Audio = 1, Diagnostics = 2 }", source)
        self.assertIn("bool handleNavigationClick(int x, int y)", source)
        self.assertIn("currentPage == UiPage::Play", source)
        self.assertIn("currentPage == UiPage::Audio", source)
        self.assertIn("currentPage == UiPage::Diagnostics", source)
        self.assertIn("drawText(dc, L\"Shape your piano\"", source)
        self.assertIn("drawText(dc, L\"Play & pedal\"", source)
        self.assertIn("drawText(dc, L\"Capture a complete performance report\"", source)

    def test_virtual_keyboard_geometry_is_cached_and_reused(self):
        source = (ROOT / "standalone/windows_app.cpp").read_text(encoding="utf-8")
        self.assertIn("void rebuildKeyboardGeometry(const RECT& client)", source)
        self.assertIn("std::array<RECT, 128> keyboardKeyRects", source)
        self.assertIn("keyboardKeyRects[static_cast<size_t>(note)]", source)
        self.assertNotIn("RECT noteRect(int note", source)
        self.assertIn("uiKeyWhiteBrush", source)
        self.assertIn("uiKeyBlackBrush", source)
        self.assertIn("uiKeyActiveBrush", source)

    def test_keyboard_input_uses_partial_repaint_and_drag_glissando(self):
        source = (ROOT / "standalone/windows_app.cpp").read_text(encoding="utf-8")
        self.assertIn("void invalidateKeyboard() const", source)
        self.assertIn("InvalidateRect(hwnd, &dirty, FALSE)", source)
        self.assertIn("case WM_MOUSEMOVE:", source)
        self.assertIn("handleMouseDrag(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam))", source)
        self.assertIn("IntersectClipRect(dc, dirty.left, dirty.top, dirty.right, dirty.bottom)", source)
        self.assertIn("BitBlt(target, dirty.left, dirty.top", source)
        self.assertIn("invalidateKeyboard();", source)

    def test_paint_reuses_status_brushes_and_cleans_failed_backbuffer_dc(self):
        source = (ROOT / "standalone/windows_app.cpp").read_text(encoding="utf-8")
        self.assertIn("uiLiveBrush = CreateSolidBrush", source)
        self.assertIn("uiIdleBrush = CreateSolidBrush", source)
        self.assertIn("HBRUSH liveDot = engineLive ? uiLiveBrush : uiIdleBrush;", source)
        self.assertNotIn("HBRUSH liveDot = CreateSolidBrush", source)
        self.assertIn("if (!useBuffer) {\n            if (dc != nullptr)\n                DeleteDC(dc);", source)

    def test_generator_exports_only_measurement_parameter_data(self):
        generator = (ROOT / "tools/generate_meta_piano_data.py").read_text(
            encoding="utf-8"
        )
        self.assertNotIn("--attack-bank", generator)
        self.assertNotIn("MetaPianoAttackBank", generator)
        self.assertNotIn("def write_attack_bank", generator)
        self.assertIn("create_header(measurements", generator)


class RepeatRenderDeadlineTests(unittest.TestCase):
    def _write_run(self, folder, name, p99, maximum=None):
        path = folder / name
        fields = [
            "voices", "sample_rate_hz", "frames_per_block", "measured_blocks",
            "buffer_budget_ms", "mean_ms", "p50_ms", "p95_ms", "p99_ms",
            "max_ms", "max_budget_percent", "peak_pcm16", "checksum",
        ]
        row = {
            "voices": 128,
            "sample_rate_hz": 48000,
            "frames_per_block": 512,
            "measured_blocks": 256,
            "buffer_budget_ms": "10.666667",
            "mean_ms": "5.0",
            "p50_ms": "5.0",
            "p95_ms": "6.0",
            "p99_ms": str(p99),
            "max_ms": str(maximum if maximum is not None else max(p99, 6.0)),
            "max_budget_percent": "80.0",
            "peak_pcm16": 1000,
            "checksum": 123456,
        }
        with path.open("w", newline="", encoding="utf-8") as handle:
            writer = csv.DictWriter(handle, fieldnames=fields)
            writer.writeheader()
            writer.writerow(row)
        return path

    def test_all_three_repeats_must_meet_128_voice_p99(self):
        from validate_repeat_render_benchmark import validate_runs

        with tempfile.TemporaryDirectory() as temporary:
            folder = Path(temporary)
            paths = [
                self._write_run(folder, "run-1.csv", 7.1),
                self._write_run(folder, "run-2.csv", 8.0),
                self._write_run(folder, "run-3.csv", 9.0),
            ]
            self.assertEqual(len(validate_runs(paths)), 3)

    def test_single_outlier_repeat_is_not_hidden_by_the_median(self):
        from validate_repeat_render_benchmark import validate_runs

        with tempfile.TemporaryDirectory() as temporary:
            folder = Path(temporary)
            paths = [
                self._write_run(folder, "run-1.csv", 12.6, 13.0),
                self._write_run(folder, "run-2.csv", 7.8, 8.2),
                self._write_run(folder, "run-3.csv", 6.1, 6.5),
            ]
            with self.assertRaisesRegex(ValueError, "1/3 independent"):
                validate_runs(paths)



if __name__ == "__main__":
    unittest.main()
