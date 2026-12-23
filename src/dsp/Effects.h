// Shared send effects: stereo chorus, echo, and feedback-delay-network reverb.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace fmvst {
namespace detail {
inline double finiteOr(double value, double fallback) {
    return std::isfinite(value) ? value : fallback;
}
inline double safeSampleRate(double rate) {
    return std::isfinite(rate) && rate >= 8000.0 && rate <= 384000.0
        ? rate : 48000.0;
}
inline double safeCutoff(double hz, double rate, double fallback) {
    const double limit = std::max(20.0, rate * 0.45);
    return std::clamp(finiteOr(hz, fallback), 20.0, limit);
}
} // namespace detail

class Chorus {
public:
    void prepare(double rate) {
        sr = detail::safeSampleRate(rate);
        buf.assign(static_cast<size_t>(sr * 0.08) + 4, 0.f);
        wr = 0;
        phase = 0;
        fed = 0;
        prepared = true;
    }

    void set(double hz, double depthSec, double delaySec, double feed) {
        lfo = std::clamp(detail::finiteOr(hz, 0.8), 0.05, 10.0);
        depth = std::clamp(detail::finiteOr(depthSec, 0.004), 0.0, 0.01);
        base = std::clamp(detail::finiteOr(delaySec, 0.012), 0.001, 0.06);
        feedback = static_cast<float>(std::clamp(detail::finiteOr(feed, 0.0), 0.0, 0.8));
    }

    void process(float in, float& l, float& r) {
        if (!prepared || buf.empty()) return;
        buf[wr] = in + fed * feedback;
        phase += lfo / sr;
        if (phase >= 1.0) phase -= std::floor(phase);
        const float a = tap(base + depth * std::sin(6.283185307 * phase));
        const float b = tap(base + 0.003 + depth * std::cos(6.283185307 * phase));
        l += a;
        r += b;
        fed = (a + b) * 0.5f;
        wr = (wr + 1) % static_cast<int>(buf.size());
    }

private:
    float tap(double sec) const {
        const int n = static_cast<int>(buf.size());
        double p = wr - sec * sr;
        // set() clamps the tap delay to less than one ring in either
        // direction. One correction is sufficient and avoids a sample-rate
        // dependent loop in this per-sample audio hot path.
        if (p < 0.0)
            p += n;
        else if (p >= n)
            p -= n;
        const int i = static_cast<int>(p);
        const float f = static_cast<float>(p - i);
        return buf[static_cast<size_t>(i)] * (1.f - f)
             + buf[static_cast<size_t>((i + 1) % n)] * f;
    }

    std::vector<float> buf;
    double sr = 48000.0, phase = 0.0, lfo = 0.8, depth = 0.004, base = 0.012;
    float feedback = 0.f, fed = 0.f;
    int wr = 0;
    bool prepared = false;
};

class Echo {
public:
    void prepare(double rate) {
        sr = detail::safeSampleRate(rate);
        const size_t samples = static_cast<size_t>(sr * 1.6) + 4;
        for (auto& b : buf) b.assign(samples, 0.f);
        wr = 0;
        lp[0] = lp[1] = 0.f;
        prepared = true;
    }

    void set(double left, double right, double feed) {
        timeL = std::clamp(detail::finiteOr(left, 0.25), 0.005, 1.5);
        timeR = std::clamp(detail::finiteOr(right, 0.375), 0.005, 1.5);
        feedback = static_cast<float>(std::clamp(detail::finiteOr(feed, 0.35), 0.0, 0.85));
    }

    void process(float in, float& l, float& r) {
        if (!prepared || buf[0].empty() || buf[1].empty()) return;
        const int n = static_cast<int>(buf[0].size());
        const float a = read(0, timeL), b = read(1, timeR);
        lp[0] += 0.45f * (a - lp[0]);
        lp[1] += 0.45f * (b - lp[1]);
        buf[0][static_cast<size_t>(wr)] = in + lp[1] * feedback;
        buf[1][static_cast<size_t>(wr)] = in + lp[0] * feedback;
        l += a;
        r += b;
        wr = (wr + 1) % n;
    }

private:
    float read(int c, double sec) const {
        const int n = static_cast<int>(buf[0].size());
        double p = wr - sec * sr;
        // Echo delay is positive and never exceeds the 1.6 s ring;
        // a single wrap keeps the interpolation index inside the ring.
        if (p < 0.0)
            p += n;
        else if (p >= n)
            p -= n;
        const int i = static_cast<int>(p);
        const float f = static_cast<float>(p - i);
        const auto& channel = buf[static_cast<size_t>(c)];
        return channel[static_cast<size_t>(i)] * (1.f - f)
             + channel[static_cast<size_t>((i + 1) % n)] * f;
    }

    std::vector<float> buf[2];
    double sr = 48000.0, timeL = 0.25, timeR = 0.375;
    float feedback = 0.35f, lp[2] = {0.f, 0.f};
    int wr = 0;
    bool prepared = false;
};

class Reverb {
public:
    void prepare(double rate, double t60 = 2.4, double dampHz = 4500.0) {
        sr = detail::safeSampleRate(rate);
        const double decay = std::clamp(detail::finiteOr(t60, 2.4), 0.2, 12.0);
        const double cutoff = detail::safeCutoff(dampHz, sr, 4500.0);
        static const double ms[8] = {31.3, 37.1, 41.9, 47.3, 53.7, 59.9, 67.1, 73.3};
        for (int i = 0; i < 8; ++i) {
            line[i].set(static_cast<int>(ms[i] * 0.001 * sr));
            gain[i] = static_cast<float>(std::pow(10.0, -3.0 * ms[i] * 0.001 / decay));
        }
        damp = static_cast<float>(1.0 - std::exp(-6.283185307 * cutoff / sr));
        lineMs = {31.3, 37.1, 41.9, 47.3, 53.7, 59.9, 67.1, 73.3};
        input.set(static_cast<int>(0.05 * sr));
        static const double early[2][4] = {{7.1, 13.7, 19.9, 29.3}, {9.3, 15.1, 23.3, 31.9}};
        for (int c = 0; c < 2; ++c)
            for (int k = 0; k < 4; ++k)
                tap[c][k] = static_cast<int>(early[c][k] * 0.001 * sr);
        prepared = true;
    }

    void tune(double t60, double dampHz) {
        if (!prepared) return;
        const double decay = std::clamp(detail::finiteOr(t60, 2.4), 0.2, 12.0);
        const double cutoff = detail::safeCutoff(dampHz, sr, 4500.0);
        for (int i = 0; i < 8; ++i)
            gain[i] = static_cast<float>(
                std::pow(10.0, -3.0 * lineMs[static_cast<size_t>(i)] * 0.001 / decay));
        damp = static_cast<float>(1.0 - std::exp(-6.283185307 * cutoff / sr));
    }

    void process(float in, float& l, float& r) {
        if (!prepared) return;
        input.put(in);
        float er[2] = {0.f, 0.f};
        for (int c = 0; c < 2; ++c)
            for (int k = 0; k < 4; ++k)
                er[c] += input.ago(tap[c][k]) * (0.34f - 0.06f * k);
        // input.put() has advanced pos to the next write slot; the
        // maximum-delay tap (buffer size - 1) therefore reads exactly pos.
        const float pre = input.buf[static_cast<size_t>(input.pos)] * 0.22f;
        float v[8];
        for (int i = 0; i < 8; ++i) {
            line[i].store += damp * (line[i].buf[static_cast<size_t>(line[i].pos)] - line[i].store);
            v[i] = line[i].store * gain[i];
        }
        l += er[0] * 0.5f + 0.55f * (v[0] - v[2] + v[4] - v[6]);
        r += er[1] * 0.5f + 0.55f * (v[1] - v[3] + v[5] - v[7]);
        for (int step = 1; step < 8; step <<= 1)
            for (int i = 0; i < 8; ++i)
                if (!(i & step)) {
                    const float a = v[i], b = v[i + step];
                    v[i] = a + b;
                    v[i + step] = a - b;
                }
        for (int i = 0; i < 8; ++i)
            line[i].put(v[i] * 0.35355339f + pre * ((i & 2) ? -1.f : 1.f));
    }

private:
    struct Delay {
        std::vector<float> buf;
        int pos = 0;
        float store = 0.f;

        void set(int n) {
            buf.assign(static_cast<size_t>(std::max(1, n)), 0.f);
            pos = 0;
            store = 0.f;
        }
        void put(float x) {
            // Reverb::process is called only after prepare() has initialized
            // every delay line. pos is always kept inside the ring.
            const int size = static_cast<int>(buf.size());
            buf[static_cast<size_t>(pos)] = x;
            if (++pos == size)
                pos = 0;
        }
        float ago(int offset) const {
            // Every tap is in [0, size): early reflections are shorter than
            // the 50 ms input ring at every supported sample rate. A single
            // negative-index wrap is therefore sufficient; no modulo path.
            const int size = static_cast<int>(buf.size());
            int index = pos - offset - 1;
            if (index < 0)
                index += size;
            return buf[static_cast<size_t>(index)];
        }
    };

    Delay line[8], input;
    float gain[8] {}, damp = 0.5f;
    double sr = 48000.0;
    std::array<double, 8> lineMs {};
    int tap[2][4] {};
    bool prepared = false;
};

} // namespace fmvst