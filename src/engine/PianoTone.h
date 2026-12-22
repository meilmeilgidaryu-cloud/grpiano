#pragma once

namespace fmvst {

// Continuous 0..1 tone controls (single instrument, no multi-voicing).
// brightness : high-partial emphasis
// warmth     : low-mid body / soundboard weight
// resonance  : sympathetic string amount (also used by the host)
// space      : reverb send level
struct PianoTone {
    float brightness = 0.50f;
    float warmth = 0.65f;
    float resonance = 0.50f;
    float space = 0.45f;
};

} // namespace fmvst
