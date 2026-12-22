// Stand-alone demo: renders a short piece to piano.wav (stereo 16-bit 48 kHz).
// Build:  cmake -B build && cmake --build build
// Run:    ./build/piano_demo
#include "src/engine/Piano.h"
#include "src/dsp/Effects.h"
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace fmvst;

int main() {
    const double rate = 48000.0;
    PianoTone tone;
    std::vector<PianoVoice> voices(64);
    for (auto& v : voices) v.prepare(rate);

    Sympathetic strings;
    strings.prepare(rate, 1.7);
    Reverb hall;
    hall.prepare(rate, 4.2, 3200);

    struct Ev { double t; int note, vel; bool on; };
    std::vector<Ev> score;
    const int melody[] = {60, 64, 67, 72, 71, 67, 64, 60, 62, 65, 69, 74, 72, 69, 65, 62};
    for (int i = 0; i < 16; ++i) {
        score.push_back({i * 0.40, melody[i], 60 + (i % 4) * 12, true});
        score.push_back({i * 0.40 + 0.38, melody[i], 0, false});
    }
    for (int n : {36, 48, 55, 64, 67, 72}) {
        score.push_back({6.8, n, 90, true});
        score.push_back({9.5, n, 0, false});
    }
    for (int n : {24, 31, 100}) {
        score.push_back({10.0, n, 100, true});
        score.push_back({11.0, n, 0, false});
    }

    const int total = int(14 * rate);
    std::vector<short> out(size_t(total) * 2);
    size_t next = 0;
    uint64_t stamp = 0;
    bool pedal = false;
    for (int pos = 0; pos < total; pos += kChunk) {
        const int n = std::min(kChunk, total - pos);
        while (next < score.size() && score[next].t * rate < pos + n) {
            const Ev& e = score[next++];
            if (e.on) {
                for (auto& v : voices) if (!v.active) { v.start(0, e.note, e.vel, tone, ++stamp); break; }
            } else {
                for (auto& v : voices) if (v.active && v.held && v.note == e.note) v.release();
            }
        }

        const bool wantPedal = (pos / rate >= 6.8 && pos / rate < 9.5);
        if (wantPedal != pedal) {
            pedal = wantPedal;
            for (auto& v : voices) if (v.active) v.setSustain(pedal);
        }

        float l[kChunk] = {}, r[kChunk] = {};
        for (auto& v : voices) if (v.active) {
            float a[kChunk] = {}, b[kChunk] = {};
            v.render(a, b, n);
            for (int k = 0; k < n; ++k) { l[k] += a[k] * 0.20f; r[k] += b[k] * 0.20f; }
        }
        strings.update([&](int note) {
            if (pedal) return true;
            for (auto& v : voices) if (v.active && v.held && v.note == note) return true;
            return false;
        });
        strings.process(tone.resonance * 3.6f, l, r, n);

        for (int k = 0; k < n; ++k) {
            const float send = (l[k] + r[k]) * 0.5f * (0.20f + 0.75f * tone.space);
            hall.process(send, l[k], r[k]);
            out[size_t(pos + k) * 2] = short(std::max(-32767.f, std::min(32767.f, l[k] * 32767.f)));
            out[size_t(pos + k) * 2 + 1] = short(std::max(-32767.f, std::min(32767.f, r[k] * 32767.f)));
        }
    }

    FILE* f = std::fopen("piano.wav", "wb");
    if (!f) return 1;
    const unsigned data = unsigned(out.size()) * 2;
    const unsigned byteRate = unsigned(rate) * 4;
    const unsigned riff = 36 + data, rateU = unsigned(rate);
    const unsigned short fmt = 1, ch = 2, align = 4, bits = 16;
    const unsigned sixteen = 16;
    std::fwrite("RIFF", 1, 4, f); std::fwrite(&riff, 4, 1, f);
    std::fwrite("WAVEfmt ", 1, 8, f); std::fwrite(&sixteen, 4, 1, f);
    std::fwrite(&fmt, 2, 1, f); std::fwrite(&ch, 2, 1, f);
    std::fwrite(&rateU, 4, 1, f); std::fwrite(&byteRate, 4, 1, f);
    std::fwrite(&align, 2, 1, f); std::fwrite(&bits, 2, 1, f);
    std::fwrite("data", 1, 4, f); std::fwrite(&data, 4, 1, f);
    std::fwrite(out.data(), 2, out.size(), f);
    std::fclose(f);
    std::puts("wrote piano.wav");
    return 0;
}