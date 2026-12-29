// SPDX-License-Identifier: GPL-3.0-or-later
#include "sound/piezo.hpp"

#include <algorithm>
#include <cmath>

namespace em34xx {

namespace {
constexpr double kTwoPi = 6.283185307179586;
// The loudest level is a little under full scale: the alarm at Setup's
// "High" (5D) then peaks near -11 dBFS.
constexpr double kPeak = 0.5;
constexpr uint64_t kLatencyFrames = uint64_t(PiezoSynth::kSampleRate * PiezoSynth::kLatencyMs / 1000);
constexpr uint64_t kClickFrames = uint64_t(PiezoSynth::kSampleRate * PiezoSynth::kClickMs / 1000);
// Starts and stops ramp over 1 ms, so the sound does not pop.
constexpr double kRamp = kPeak / (PiezoSynth::kSampleRate / 1000.0);

uint64_t frames_of(uint64_t us) {
    return us / 1000000 * PiezoSynth::kSampleRate + us % 1000000 * PiezoSynth::kSampleRate / 1000000;
}
} // namespace

double PiezoSynth::amplitude(unsigned level) {
    return level ? kPeak * std::pow(std::min(level, 127u) / 127.0, 1.8) : 0.0;
}

void PiezoSynth::sound(const SoundEvent& e) {
    if (!enabled_.load(std::memory_order_relaxed)) return;
    const size_t head = head_.load(std::memory_order_relaxed);
    if (head - tail_.load(std::memory_order_acquire) >= queue_.size()) return;
    queue_[head % queue_.size()] = e;
    head_.store(head + 1, std::memory_order_release);
}

bool PiezoSynth::pop(SoundEvent& e) {
    const size_t tail = tail_.load(std::memory_order_relaxed);
    if (tail == head_.load(std::memory_order_acquire)) return false;
    e = queue_[tail % queue_.size()];
    tail_.store(tail + 1, std::memory_order_release);
    return true;
}

void PiezoSynth::drop_all() {
    SoundEvent e;
    while (pop(e)) {}
    have_next_ = false;
    anchored_ = false;
    tone_ = false;
    click_left_ = 0;
}

// The frame an event plays at: its distance in emulated time from the
// anchor event, so sounds keep the firmware's lengths and spacing. The
// anchor moves, while nothing sounds, when the emulation has drifted more
// than the latency from the host's clock (a pause, another speed, a new
// machine's time starting again at 0).
uint64_t PiezoSynth::due_frame(const SoundEvent& e) {
    const uint64_t ideal = pos_ + kLatencyFrames;
    const bool idle = !tone_ && click_left_ == 0;
    uint64_t due = anchored_ && e.time_us >= anchor_us_ ? anchor_frame_ + frames_of(e.time_us - anchor_us_) : 0;
    const bool drifted = due + kLatencyFrames < ideal || due > ideal + kLatencyFrames;
    const bool far_ahead = due > ideal + kSampleRate;   // emulation well ahead even mid-sound
    if (!anchored_ || e.time_us < anchor_us_ || (idle && drifted) || far_ahead) {
        anchored_ = true;
        anchor_us_ = e.time_us;
        anchor_frame_ = due = ideal;
    }
    return std::max(due, pos_);
}

void PiezoSynth::apply(const SoundEvent& e) {
    switch (e.kind) {
    case SoundEvent::Kind::ToneOn:
        tone_ = true;
        tone_amp_ = amplitude(e.level);
        break;
    case SoundEvent::Kind::ToneOff: tone_ = false; break;
    case SoundEvent::Kind::Click:
        click_left_ = kClickFrames;
        click_amp_ = amplitude(e.level);
        break;
    }
}

void PiezoSynth::render(float* out, size_t frames) {
    if (silence_.exchange(false)) drop_all();
    if (!enabled_.load()) drop_all();
    const double step = kTwoPi * kPitchHz / kSampleRate;
    for (size_t i = 0; i < frames; ++i, ++pos_) {
        for (;;) {
            if (!have_next_) {
                if (!pop(next_)) break;
                have_next_ = true;
                next_due_ = due_frame(next_);
            }
            if (next_due_ > pos_) break;
            apply(next_);
            have_next_ = false;
        }
        const double target = std::max(tone_ ? tone_amp_ : 0.0, click_left_ ? click_amp_ : 0.0);
        env_ += std::clamp(target - env_, -kRamp, kRamp);
        if (click_left_) --click_left_;
        out[i] = float(env_ * std::sin(phase_));
        phase_ += step;
        if (phase_ >= kTwoPi) phase_ -= kTwoPi;
    }
}

} // namespace em34xx
