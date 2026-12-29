// SPDX-License-Identifier: GPL-3.0-or-later
// The host's default audio output, playing a PiezoSynth (miniaudio: WASAPI,
// DirectSound or WinMM on Windows 7 and later, Core Audio, PulseAudio or
// ALSA). Where no output opens, the terminal is silent: nothing stands in
// for its sound.
#pragma once

#include <memory>

namespace em34xx {

class PiezoSynth;

class AudioOutput {
public:
    explicit AudioOutput(PiezoSynth& synth);
    ~AudioOutput();
    AudioOutput(const AudioOutput&) = delete;
    AudioOutput& operator=(const AudioOutput&) = delete;

    // Opens and starts the default output, if it is not running. False (and
    // logged) when none opens. EM34XX_AUDIO=none in the environment keeps
    // it closed (the test suites set it). May block briefly: not on the
    // emulation thread.
    bool start();
    // Stops and closes it.
    void stop();
    bool running() const;

private:
    struct Device;
    PiezoSynth& synth_;
    std::unique_ptr<Device> device_;
};

} // namespace em34xx
