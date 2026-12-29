// SPDX-License-Identifier: GPL-3.0-or-later
// The terminal's piezo (sound/piezo.hpp), measured on what it renders.
#include "sound/piezo.hpp"

#include <doctest/doctest.h>

#include <cmath>
#include <vector>

using namespace em34xx;

namespace {

constexpr double kRate = PiezoSynth::kSampleRate;

SoundEvent event(SoundEvent::Kind kind, uint64_t time_us, unsigned level = 0) {
    SoundEvent e;
    e.kind = kind;
    e.time_us = time_us;
    e.level = uint8_t(level);
    return e;
}

// Renders `ms` of output in 1 ms blocks while the emulated time runs with
// it. Each event is handed over once its time is `lag_ms` (rounded up to a
// multiple of `batch_ms`) behind, as an emulation thread that runs in
// slices delivers them.
std::vector<float> play(PiezoSynth& synth, std::vector<SoundEvent> events, double ms, double batch_ms = 1,
                        double lag_ms = 0) {
    std::vector<float> out;
    const size_t block = size_t(kRate / 1000);
    size_t next = 0;
    for (double t = 0; t < ms; t += 1) {
        const double delivered = std::floor(t / batch_ms) * batch_ms - lag_ms;
        while (next < events.size() && double(events[next].time_us) <= delivered * 1000) synth.sound(events[next++]);
        out.resize(out.size() + block);
        synth.render(out.data() + out.size() - block, block);
    }
    return out;
}

struct Burst {
    double start_ms = -1, end_ms = -1, peak = 0, pitch_hz = 0;
};

// Where the sound is on (above 1% of the peak), its peak and its pitch.
std::vector<Burst> bursts(const std::vector<float>& s) {
    std::vector<Burst> out;
    double peak = 0;
    for (float x : s) peak = std::max(peak, double(std::fabs(x)));
    const double threshold = peak / 100;
    const size_t gap = size_t(kRate / 1000);   // quieter than that for 1 ms: ended
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && std::fabs(s[i]) <= threshold) ++i;
        if (i == s.size()) break;
        const size_t begin = i;
        size_t last = i, crossings = 0, first_cross = 0, last_cross = 0;
        double p = 0;
        for (; i < s.size() && i - last < gap; ++i) {
            if (std::fabs(s[i]) > threshold) last = i;
            p = std::max(p, double(std::fabs(s[i])));
            if (i > begin && s[i - 1] < 0 && s[i] >= 0) {
                if (!crossings) first_cross = i;
                last_cross = i;
                ++crossings;
            }
        }
        Burst b;
        b.start_ms = double(begin) * 1000 / kRate;
        b.end_ms = double(last + 1) * 1000 / kRate;
        b.peak = p;
        if (crossings > 1) b.pitch_hz = double(crossings - 1) * kRate / double(last_cross - first_cross);
        out.push_back(b);
    }
    return out;
}

using K = SoundEvent::Kind;

} // namespace

TEST_CASE("piezo: loudness follows the level, as the recorded clicker steps") {
    CHECK(PiezoSynth::amplitude(0) == 0.0);
    for (unsigned l = 1; l < 127; ++l) CHECK(PiezoSynth::amplitude(l) < PiezoSynth::amplitude(l + 1));
    // Clicker High, 4, 3, 2 (48, 3F, 1F, 18) measured 0, -0.8, -12.0 and
    // -18.4 dB on a real 3477.
    const double high = PiezoSynth::amplitude(0x48);
    const unsigned levels[] = {0x3F, 0x1F, 0x18};
    const double measured[] = {-0.8, -12.0, -18.4};
    for (int i = 0; i < 3; ++i) CHECK(std::fabs(20 * std::log10(PiezoSynth::amplitude(levels[i]) / high) - measured[i]) < 1.5);
}

TEST_CASE("piezo: the alarm sounds at 3.43 kHz for as long as the firmware holds it") {
    PiezoSynth synth;
    // An invalid key: on at level 1F for 13 ticks of the 50 Hz timer.
    const auto out = play(synth, {event(K::ToneOn, 100000, 0x1F), event(K::ToneOff, 360000)}, 600);
    const auto b = bursts(out);
    REQUIRE(b.size() == 1);
    CHECK(b[0].end_ms - b[0].start_ms == doctest::Approx(260).epsilon(0.01));
    CHECK(b[0].pitch_hz == doctest::Approx(PiezoSynth::kPitchHz).epsilon(0.002));
    CHECK(b[0].peak == doctest::Approx(PiezoSynth::amplitude(0x1F)).epsilon(0.01));
    // It plays a fixed latency behind the terminal.
    CHECK(b[0].start_ms == doctest::Approx(100 + PiezoSynth::kLatencyMs).epsilon(0.01));
}

TEST_CASE("piezo: lengths and spacing hold when events arrive late and in bursts") {
    PiezoSynth synth;
    // Three clicks 200 ms apart (selecting a clicker volume in Setup), then
    // an alarm; each delivered up to 16 ms late, in 16 ms batches.
    std::vector<SoundEvent> ev = {event(K::Click, 50000, 0x48), event(K::Click, 250000, 0x48),
                                  event(K::Click, 450000, 0x48), event(K::ToneOn, 700000, 0x5D),
                                  event(K::ToneOff, 960000)};
    const auto b = bursts(play(synth, ev, 1200, 16));
    REQUIRE(b.size() == 4);
    for (int i = 0; i < 3; ++i) CHECK(b[i].end_ms - b[i].start_ms == doctest::Approx(PiezoSynth::kClickMs + 1).epsilon(0.1));
    CHECK(b[1].start_ms - b[0].start_ms == doctest::Approx(200).epsilon(0.002));
    CHECK(b[2].start_ms - b[1].start_ms == doctest::Approx(200).epsilon(0.002));
    CHECK(b[3].end_ms - b[3].start_ms == doctest::Approx(260).epsilon(0.01));
    CHECK(b[3].peak == doctest::Approx(PiezoSynth::amplitude(0x5D)).epsilon(0.01));
}

TEST_CASE("piezo: a new level while the alarm sounds") {
    PiezoSynth synth;
    const auto out = play(synth, {event(K::ToneOn, 10000, 0x07), event(K::ToneOn, 110000, 0x40),
                                  event(K::ToneOff, 210000)}, 300);
    auto peak_between = [&out](double from_ms, double to_ms) {
        double p = 0;
        for (size_t i = size_t(from_ms * kRate / 1000); i < size_t(to_ms * kRate / 1000); ++i) p = std::max(p, double(std::fabs(out[i])));
        return p;
    };
    const double lat = PiezoSynth::kLatencyMs;
    CHECK(peak_between(lat + 20, lat + 100) == doctest::Approx(PiezoSynth::amplitude(0x07)).epsilon(0.01));
    CHECK(peak_between(lat + 120, lat + 200) == doctest::Approx(PiezoSynth::amplitude(0x40)).epsilon(0.01));
}

TEST_CASE("piezo: switched off, it is silent and keeps nothing for later") {
    PiezoSynth synth;
    synth.set_enabled(false);
    auto out = play(synth, {event(K::ToneOn, 1000, 0x1F)}, 200);
    CHECK(bursts(out).empty());
    synth.set_enabled(true);
    out = play(synth, {event(K::Click, 10000, 0x1F)}, 200);
    const auto b = bursts(out);   // the click alone: that alarm was dropped
    REQUIRE(b.size() == 1);
    CHECK(b[0].end_ms - b[0].start_ms < 20);

    // Switched off while the alarm sounds: it stops at once.
    PiezoSynth on;
    play(on, {event(K::ToneOn, 1000, 0x1F)}, 100);
    on.set_enabled(false);
    const auto rest = play(on, {}, 50);
    CHECK(std::fabs(rest.back()) == 0.0f);
}

TEST_CASE("piezo: silence() stops an alarm the old machine left on; the next machine's time starts again") {
    PiezoSynth synth;
    play(synth, {event(K::ToneOn, 500000, 0x1F)}, 600);   // the machine's time is past 0.5 s
    synth.silence();
    auto out = play(synth, {}, 20);
    CHECK(std::fabs(out.back()) == 0.0f);
    // Events queued while nothing played (no output open) are dropped too.
    synth.sound(event(K::ToneOn, 700000, 0x1F));
    synth.sound(event(K::ToneOff, 960000));
    synth.silence();
    CHECK(bursts(play(synth, {}, 400)).empty());
    // A new machine: its first alarm at 10 ms of its own time still plays.
    out = play(synth, {event(K::ToneOn, 10000, 0x1F), event(K::ToneOff, 60000)}, 200);
    const auto b = bursts(out);
    REQUIRE(b.size() == 1);
    CHECK(b[0].end_ms - b[0].start_ms == doctest::Approx(50).epsilon(0.03));
}
