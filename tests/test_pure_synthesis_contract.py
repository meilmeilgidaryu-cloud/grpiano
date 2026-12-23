"""Guard the instrument against accidentally reintroducing sample playback."""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]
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
                        extension_pattern = re.escape(forbidden.lower()) + r"(?=[\\"'\\s/\\\\]|$)"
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

    def test_generator_exports_only_measurement_parameter_data(self):
        generator = (ROOT / "tools/generate_meta_piano_data.py").read_text(
            encoding="utf-8"
        )
        self.assertNotIn("--attack-bank", generator)
        self.assertNotIn("MetaPianoAttackBank", generator)
        self.assertNotIn("def write_attack_bank", generator)
        self.assertIn("create_header(measurements", generator)


if __name__ == "__main__":
    unittest.main()
