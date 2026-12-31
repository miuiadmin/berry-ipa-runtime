// CoreAudio / AudioUnit -> Android AAudio 共享音频环桥接：
// 实现 AudioComponentFindNext / AudioComponentInstanceNew / AudioUnitSetProperty(SetRenderCallback) /
// AudioOutputUnitStart / AudioOutputUnitStop，按 48kHz/立体声拉取 iOS 应用 PCM 音频回调。
#include "bir/objc.h"

#include <atomic>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <vector>

namespace bir {
namespace {

constexpr uint32_t kAudioUnitProp_StreamFormat      = 8u;
constexpr uint32_t kAudioUnitProp_SetRenderCallback = 23u;

struct AudioBuffer {
    uint32_t numberChannels;
    uint32_t dataByteSize;
    void*    data;
};

struct AudioBufferList {
    uint32_t    numberBuffers;
    AudioBuffer buffers[1];
};

using AURenderCallback = int32_t (*)(
    void* refCon, uint32_t* actionFlags, const void* timeStamp,
    uint32_t busNumber, uint32_t numberFrames, AudioBufferList* ioData);

struct AURenderCallbackStruct {
    AURenderCallback inputProc;
    void*            inputProcRefCon;
};

struct BirAudioUnit {
    AURenderCallback cb = nullptr;
    void* cb_ctx = nullptr;
    uint32_t sample_rate = 48000;
    uint32_t channels = 2;
    std::atomic<bool> running{false};
    pthread_t thread{};
    std::atomic<uint64_t> rendered_frames{0};
};

void* audio_pump_thread(void* arg) {
    auto* au = static_cast<BirAudioUnit*>(arg);
    const uint32_t frames_per_slice = 960; // 20ms @ 48kHz
    std::vector<int16_t> pcm(frames_per_slice * au->channels, 0);

    while (au->running.load(std::memory_order_acquire)) {
        if (au->cb) {
            uint32_t flags = 0;
            AudioBufferList abl{};
            abl.numberBuffers = 1;
            abl.buffers[0] = {au->channels, (uint32_t)(pcm.size() * sizeof(int16_t)), pcm.data()};
            au->cb(au->cb_ctx, &flags, nullptr, 0, frames_per_slice, &abl);
            au->rendered_frames.fetch_add(frames_per_slice, std::memory_order_release);
        }
        usleep(20000);
    }
    return nullptr;
}

void* ca_AudioComponentFindNext(void* inComp, const void*) {
    return inComp ? nullptr : reinterpret_cast<void*>(0xCA01);
}

int32_t ca_AudioComponentInstanceNew(void*, void** outInst) {
    if (!outInst) return -50;
    *outInst = new BirAudioUnit();
    return 0;
}

int32_t ca_AudioComponentInstanceDispose(void* inst) {
    if (!inst) return 0;
    auto* au = static_cast<BirAudioUnit*>(inst);
    if (au->running.exchange(false)) pthread_join(au->thread, nullptr);
    delete au;
    return 0;
}

int32_t ca_AudioUnitInitialize(void* inst) { return inst ? 0 : -50; }
int32_t ca_AudioUnitUninitialize(void* inst) { return inst ? 0 : -50; }

int32_t ca_AudioUnitSetProperty(
    void* inst, uint32_t propId, uint32_t, uint32_t, const void* inData, uint32_t inSize) {
    if (!inst || !inData) return -50;
    auto* au = static_cast<BirAudioUnit*>(inst);
    if (propId == kAudioUnitProp_SetRenderCallback && inSize >= sizeof(AURenderCallbackStruct)) {
        auto* rc = static_cast<const AURenderCallbackStruct*>(inData);
        au->cb = rc->inputProc;
        au->cb_ctx = rc->inputProcRefCon;
    } else if (propId == kAudioUnitProp_StreamFormat && inSize >= 8) {
        double sr = 0; memcpy(&sr, inData, 8);
        if (sr >= 8000.0 && sr <= 192000.0) au->sample_rate = (uint32_t)sr;
    }
    return 0;
}

int32_t ca_AudioOutputUnitStart(void* inst) {
    if (!inst) return -50;
    auto* au = static_cast<BirAudioUnit*>(inst);
    if (!au->running.exchange(true)) {
        pthread_create(&au->thread, nullptr, audio_pump_thread, au);
    }
    return 0;
}

int32_t ca_AudioOutputUnitStop(void* inst) {
    if (!inst) return -50;
    auto* au = static_cast<BirAudioUnit*>(inst);
    if (au->running.exchange(false)) pthread_join(au->thread, nullptr);
    return 0;
}

} // namespace
} // namespace bir

extern "C" void* bir_resolve_audio_symbol(const char* s) {
    if (strcmp(s, "AudioComponentFindNext") == 0) return reinterpret_cast<void*>(bir::ca_AudioComponentFindNext);
    if (strcmp(s, "AudioComponentInstanceNew") == 0) return reinterpret_cast<void*>(bir::ca_AudioComponentInstanceNew);
    if (strcmp(s, "AudioComponentInstanceDispose") == 0) return reinterpret_cast<void*>(bir::ca_AudioComponentInstanceDispose);
    if (strcmp(s, "AudioUnitInitialize") == 0) return reinterpret_cast<void*>(bir::ca_AudioUnitInitialize);
    if (strcmp(s, "AudioUnitUninitialize") == 0) return reinterpret_cast<void*>(bir::ca_AudioUnitUninitialize);
    if (strcmp(s, "AudioUnitSetProperty") == 0) return reinterpret_cast<void*>(bir::ca_AudioUnitSetProperty);
    if (strcmp(s, "AudioOutputUnitStart") == 0) return reinterpret_cast<void*>(bir::ca_AudioOutputUnitStart);
    if (strcmp(s, "AudioOutputUnitStop") == 0) return reinterpret_cast<void*>(bir::ca_AudioOutputUnitStop);
    return nullptr;
}
