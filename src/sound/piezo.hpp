// SPDX-License-Identifier: GPL-3.0-or-later
// The terminal's piezo sounder (docs/sound.md): one resonance near 3.43 kHz,
// sounded while the firmware holds the alarm on and for a short burst at
// each click, at the level the firmware sets. Events arrive stamped with
// the terminal's own time (SoundEvent) and are played at that spacing, a
// fixed latency behind, so a sound lasts as long as the firmware holds it
// whatever the host's scheduling.
#pragma once

#include "machine/peripherals.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace em34xx {

class PiezoSynth : public SoundOutput {
public:
    static constexpr double kPitchHz = 3430.0;     // observed, 3477 recording
    static constexpr double kClickMs = 12.0;       // observed, 3477 recording
    static constexpr double kLatencyMs = 50.0;
    static constexpr unsigned kSampleRate = 48000;

    // Peak amplitude (0..1) of a sound at `level` (0-127): proportional to
    // level^1.8 (hypothesis, from the recorded clicker steps).
    static double amplitude(unsigned level);

    // Emulation thread, machine lock held: never blocks. Dropped while
    // switched off, or when the queue is full.
    void sound(const SoundEvent& e) override;

    // Any thread. Off: silent at once and events are dropped.
    void set_enabled(bool on) { enabled_.store(on); }
    bool enabled() const { return enabled_.load(); }
    // Any thread: whatever sounds stops at once and the timeline starts
    // again (the machine that made it is gone).
    void silence() { silence_.store(true); }

    // Audio thread: the next `frames` mono samples at kSampleRate.
    void render(float* out, size_t frames);

private:
    bool pop(SoundEvent& e);
    void drop_all();
    void apply(const SoundEvent& e);
    uint64_t due_frame(const SoundEvent& e);

    // Single producer (the emulation thread), single consumer (audio).
    std::array<SoundEvent, 256> queue_{};
    std::atomic<size_t> head_{0}, tail_{0};
    std::atomic<bool> enabled_{true};
    std::atomic<bool> silence_{false};

    // Audio thread only.
    uint64_t pos_ = 0;              // frames rendered
    bool anchored_ = false;
    uint64_t anchor_us_ = 0, anchor_frame_ = 0;
    bool have_next_ = false;
    SoundEvent next_{};
    uint64_t next_due_ = 0;
    bool tone_ = false;
    double tone_amp_ = 0, click_amp_ = 0, env_ = 0, phase_ = 0;
    uint64_t click_left_ = 0;
};

} // namespace em34xx
