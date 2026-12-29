// SPDX-License-Identifier: GPL-3.0-or-later
#include "sound/audio_output.hpp"

#include "sound/piezo.hpp"
#include "util/log.hpp"

#include <miniaudio.h>

#include <cstdlib>
#include <cstring>
#include <thread>

namespace em34xx {

struct AudioOutput::Device {
    ma_device device{};
};

namespace {
void callback(ma_device* device, void* out, const void*, ma_uint32 frames) {
    static_cast<PiezoSynth*>(device->pUserData)->render(static_cast<float*>(out), frames);
}

// On Windows miniaudio initialises COM (multithreaded) on the thread that
// opens or closes the device. A GUI's thread must stay as it is (the shell's
// file dialogs need a single-threaded apartment), so that is done on a
// thread of its own.
template<class F>
void off_thread(F f) {
    std::thread(f).join();
}
} // namespace

AudioOutput::AudioOutput(PiezoSynth& synth) : synth_(synth) {}

AudioOutput::~AudioOutput() { stop(); }

bool AudioOutput::start() {
    if (device_) return true;
    const char* env = std::getenv("EM34XX_AUDIO");
    if (env && std::strcmp(env, "none") == 0) return false;
    ma_device_config config = ma_device_config_init(ma_device_type_playback);
    config.playback.format = ma_format_f32;
    config.playback.channels = 1;
    config.sampleRate = PiezoSynth::kSampleRate;
    config.dataCallback = callback;
    config.pUserData = &synth_;
    synth_.silence();   // nothing played what was queued while it was closed
    auto d = std::make_unique<Device>();
    bool ok = false;
    off_thread([&] {
        if (ma_device_init(nullptr, &config, &d->device) != MA_SUCCESS) {
            LOG_INFO("sound", "no audio output: the terminal is silent");
            return;
        }
        ok = ma_device_start(&d->device) == MA_SUCCESS;
        if (!ok) {
            LOG_INFO("sound", "the audio output does not start: the terminal is silent");
            ma_device_uninit(&d->device);
        }
    });
    if (!ok) return false;
    LOG_DEBUG("sound", "audio output: %s", d->device.playback.name);
    device_ = std::move(d);
    return true;
}

void AudioOutput::stop() {
    if (!device_) return;
    off_thread([this] { ma_device_uninit(&device_->device); });
    device_.reset();
}

bool AudioOutput::running() const { return device_ != nullptr; }

} // namespace em34xx
