// CoreAudio / AudioUnit & AudioToolbox AudioQueue -> Android AAudio 桥接：
// 实现 AudioComponentFindNext / AudioComponentInstanceNew / AudioUnitSetProperty(SetRenderCallback) /
// AudioOutputUnitStart / AudioOutputUnitStop 以及 AudioQueueNewOutput / Start / Stop / Dispose 等。
// Android 端直连 AAudioStream（48kHz 立体声 / PCM_I16 / LOW_LATENCY），若无音频服务则自动回退到 48kHz pthread 泵；
// Linux/macOS 宿主端保留 48kHz pthread 渲染泵，便于原生与 ARM64 Docker 单元测试验证 AURenderCallback 与 AudioQueue 回调。
#include "bir/objc.h"

#include <atomic>
#include <mutex>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vector>

#ifdef __ANDROID__
#include <aaudio/AAudio.h>
#endif

namespace bir {
namespace {

constexpr uint32_t kAudioUnitProp_StreamFormat      = 8u;
constexpr uint32_t kAudioUnitProp_SetRenderCallback = 23u;
constexpr int32_t  kAudioParamErr                   = -50;
constexpr int32_t  kAudioMemFullErr                 = -108;

struct AudioStreamBasicDescription {
    double   mSampleRate;
    uint32_t mFormatID;
    uint32_t mFormatFlags;
    uint32_t mBytesPerPacket;
    uint32_t mFramesPerPacket;
    uint32_t mBytesPerFrame;
    uint32_t mChannelsPerFrame;
    uint32_t mBitsPerChannel;
    uint32_t mReserved;
};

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

struct AudioQueueBuffer {
    uint32_t mAudioDataBytesCapacity;
    void*    mAudioData;
    uint32_t mAudioDataByteSize;
    void*    mUserData;
    uint32_t mPacketDescriptionCapacity;
    void*    mPacketDescriptions;
    uint32_t mPacketDescriptionCount;
};

using AudioQueueOutputCallback = void (*)(void* inUserData, void* inAQ, AudioQueueBuffer* inBuffer);

struct BirAudioUnit {
    std::atomic<AURenderCallback> cb{nullptr};
    std::atomic<void*> cb_ctx{nullptr};
    std::atomic<uint32_t> sample_rate{48000u};
    std::atomic<uint32_t> channels{2u};
    std::atomic<bool> running{false};
    std::atomic<uint64_t> rendered_frames{0u};
    std::mutex mu;
    bool pthread_active = false;
    pthread_t thread{};
#ifdef __ANDROID__
    AAudioStream* aaudio_stream = nullptr;
#endif
};

struct BirAudioQueue {
    static constexpr size_t kMaxQueuedBuffers = 64u;

    AudioStreamBasicDescription format{};
    std::atomic<AudioQueueOutputCallback> cb{nullptr};
    std::atomic<void*> cb_ctx{nullptr};
    std::atomic<uint32_t> sample_rate{48000u};
    std::atomic<uint32_t> channels{2u};
    std::atomic<bool> running{false};
    std::atomic<uint64_t> rendered_frames{0u};

    std::mutex mu;
    bool pthread_active = false;
    pthread_t thread{};
#ifdef __ANDROID__
    AAudioStream* aaudio_stream = nullptr;
#endif

    // 无锁单消费者环：AudioQueueEnqueueBuffer 在 enqueue_mu 下入队，音频回调线程无锁消费。
    std::mutex enqueue_mu;
    AudioQueueBuffer* ring[kMaxQueuedBuffers]{};
    std::atomic<size_t> ring_head{0u};
    std::atomic<size_t> ring_tail{0u};
    AudioQueueBuffer* current_buf = nullptr;
    uint32_t current_offset = 0u;
    std::vector<AudioQueueBuffer*> allocated_buffers;
};

uint32_t sanitize_sample_rate(uint32_t sr) {
    return (sr >= 8000u && sr <= 192000u) ? sr : 48000u;
}

uint32_t sanitize_channels(uint32_t ch) {
    return (ch >= 1u && ch <= 2u) ? ch : 2u;
}

#ifdef __ANDROID__
bool start_aaudio_stream(
    uint32_t sample_rate,
    uint32_t channels,
    AAudioStream_dataCallback callback,
    void* user_data,
    AAudioStream** out_stream) {
    if (!out_stream) return false;
    *out_stream = nullptr;

    AAudioStreamBuilder* builder = nullptr;
    if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK || !builder) {
        return false;
    }

    const int32_t sr = static_cast<int32_t>(sanitize_sample_rate(sample_rate));
    const int32_t ch = static_cast<int32_t>(sanitize_channels(channels));

    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSampleRate(builder, sr);
    AAudioStreamBuilder_setChannelCount(builder, ch);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setDataCallback(builder, callback, user_data);

    AAudioStream* stream = nullptr;
    const aaudio_result_t open_res = AAudioStreamBuilder_openStream(builder, &stream);
    AAudioStreamBuilder_delete(builder);
    if (open_res != AAUDIO_OK || !stream) {
        return false;
    }

    const aaudio_result_t start_res = AAudioStream_requestStart(stream);
    if (start_res != AAUDIO_OK) {
        AAudioStream_close(stream);
        return false;
    }

    *out_stream = stream;
    return true;
}

void stop_aaudio_stream(AAudioStream*& stream) {
    if (!stream) return;
    AAudioStream_requestStop(stream);
    AAudioStream_close(stream);
    stream = nullptr;
}

aaudio_data_callback_result_t aaudio_unit_callback(
    AAudioStream* stream, void* userData, void* audioData, int32_t numFrames) {
    auto* au = static_cast<BirAudioUnit*>(userData);
    if (!au || !audioData || numFrames <= 0) {
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    const int32_t stream_ch = stream ? AAudioStream_getChannelCount(stream) : 0;
    const uint32_t ch = (stream_ch > 0)
        ? static_cast<uint32_t>(stream_ch)
        : sanitize_channels(au->channels.load(std::memory_order_acquire));
    const uint32_t frames = static_cast<uint32_t>(numFrames);
    const uint32_t byte_size = frames * ch * static_cast<uint32_t>(sizeof(int16_t));
    memset(audioData, 0, byte_size);

    if (!au->running.load(std::memory_order_acquire)) {
        return AAUDIO_CALLBACK_RESULT_STOP;
    }

    AURenderCallback cb = au->cb.load(std::memory_order_acquire);
    if (cb) {
        uint32_t flags = 0u;
        AudioBufferList abl{};
        abl.numberBuffers = 1u;
        abl.buffers[0] = {ch, byte_size, audioData};
        cb(au->cb_ctx.load(std::memory_order_acquire), &flags, nullptr, 0u, frames, &abl);
        au->rendered_frames.fetch_add(frames, std::memory_order_release);
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}
#endif

void* audio_pump_thread(void* arg) {
    auto* au = static_cast<BirAudioUnit*>(arg);
    const uint32_t effective_sr = sanitize_sample_rate(au->sample_rate.load(std::memory_order_acquire));
    const uint32_t effective_ch = sanitize_channels(au->channels.load(std::memory_order_acquire));
    const uint32_t frames_per_slice = effective_sr / 50u; // 20ms @ 48kHz = 960 frames
    std::vector<int16_t> pcm(static_cast<size_t>(frames_per_slice) * effective_ch, 0);

    while (au->running.load(std::memory_order_acquire)) {
        AURenderCallback cb = au->cb.load(std::memory_order_acquire);
        if (cb) {
            memset(pcm.data(), 0, pcm.size() * sizeof(int16_t));
            uint32_t flags = 0u;
            AudioBufferList abl{};
            abl.numberBuffers = 1u;
            abl.buffers[0] = {
                effective_ch,
                static_cast<uint32_t>(pcm.size() * sizeof(int16_t)),
                pcm.data()
            };
            cb(au->cb_ctx.load(std::memory_order_acquire), &flags, nullptr, 0u, frames_per_slice, &abl);
            au->rendered_frames.fetch_add(frames_per_slice, std::memory_order_release);
        }
        usleep(20000);
    }
    return nullptr;
}

void stop_audio_unit(BirAudioUnit* au) {
    if (!au) return;
    std::lock_guard<std::mutex> lk(au->mu);
    au->running.store(false, std::memory_order_release);
#ifdef __ANDROID__
    stop_aaudio_stream(au->aaudio_stream);
#endif
    if (au->pthread_active && !pthread_equal(pthread_self(), au->thread)) {
        pthread_join(au->thread, nullptr);
        au->pthread_active = false;
    }
}

void* ca_AudioComponentFindNext(void* inComp, const void*) {
    return inComp ? nullptr : reinterpret_cast<void*>(0xCA01);
}

int32_t ca_AudioComponentInstanceNew(void*, void** outInst) {
    if (!outInst) return kAudioParamErr;
    *outInst = new BirAudioUnit();
    return 0;
}

int32_t ca_AudioComponentInstanceDispose(void* inst) {
    if (!inst) return 0;
    auto* au = static_cast<BirAudioUnit*>(inst);
    stop_audio_unit(au);
    delete au;
    return 0;
}

int32_t ca_AudioUnitInitialize(void* inst) { return inst ? 0 : kAudioParamErr; }
int32_t ca_AudioUnitUninitialize(void* inst) { return inst ? 0 : kAudioParamErr; }

int32_t ca_AudioUnitSetProperty(
    void* inst, uint32_t propId, uint32_t, uint32_t, const void* inData, uint32_t inSize) {
    if (!inst || !inData) return kAudioParamErr;
    auto* au = static_cast<BirAudioUnit*>(inst);
    if (propId == kAudioUnitProp_SetRenderCallback && inSize >= sizeof(AURenderCallbackStruct)) {
        const auto* rc = static_cast<const AURenderCallbackStruct*>(inData);
        au->cb_ctx.store(rc->inputProcRefCon, std::memory_order_release);
        au->cb.store(rc->inputProc, std::memory_order_release);
    } else if (propId == kAudioUnitProp_StreamFormat && inSize >= sizeof(double)) {
        double sr = 0.0;
        memcpy(&sr, inData, sizeof(double));
        if (sr >= 8000.0 && sr <= 192000.0) {
            au->sample_rate.store(static_cast<uint32_t>(sr), std::memory_order_release);
        }
        if (inSize >= sizeof(AudioStreamBasicDescription)) {
            AudioStreamBasicDescription asbd{};
            memcpy(&asbd, inData, sizeof(asbd));
            if (asbd.mChannelsPerFrame >= 1u && asbd.mChannelsPerFrame <= 2u) {
                au->channels.store(asbd.mChannelsPerFrame, std::memory_order_release);
            }
        }
    }
    return 0;
}

int32_t ca_AudioOutputUnitStart(void* inst) {
    if (!inst) return kAudioParamErr;
    auto* au = static_cast<BirAudioUnit*>(inst);
    std::lock_guard<std::mutex> lk(au->mu);
    if (au->running.load(std::memory_order_acquire)) {
        return 0;
    }
    if (au->pthread_active && !pthread_equal(pthread_self(), au->thread)) {
        pthread_join(au->thread, nullptr);
        au->pthread_active = false;
    }
    au->running.store(true, std::memory_order_release);
#ifdef __ANDROID__
    if (start_aaudio_stream(
            au->sample_rate.load(std::memory_order_acquire),
            au->channels.load(std::memory_order_acquire),
            aaudio_unit_callback,
            au,
            &au->aaudio_stream)) {
        return 0;
    }
#endif
    if (pthread_create(&au->thread, nullptr, audio_pump_thread, au) == 0) {
        au->pthread_active = true;
        return 0;
    }
    au->running.store(false, std::memory_order_release);
    return kAudioParamErr;
}

int32_t ca_AudioOutputUnitStop(void* inst) {
    if (!inst) return kAudioParamErr;
    stop_audio_unit(static_cast<BirAudioUnit*>(inst));
    return 0;
}

// ---------- AudioToolbox AudioQueue 洁净室桥接 ----------

void aq_consume_pcm(BirAudioQueue* aq, uint8_t* dst, uint32_t bytes_needed) {
    memset(dst, 0, bytes_needed);
    uint32_t written = 0u;
    while (written < bytes_needed) {
        if (!aq->current_buf) {
            const size_t head = aq->ring_head.load(std::memory_order_relaxed);
            const size_t tail = aq->ring_tail.load(std::memory_order_acquire);
            if (head == tail) {
                break;
            }
            aq->current_buf = aq->ring[head % BirAudioQueue::kMaxQueuedBuffers];
            aq->current_offset = 0u;
            aq->ring_head.store(head + 1u, std::memory_order_release);
            if (!aq->current_buf) {
                continue;
            }
        }

        AudioQueueBuffer* buf = aq->current_buf;
        uint32_t total = buf->mAudioDataByteSize;
        if (total > buf->mAudioDataBytesCapacity) {
            total = buf->mAudioDataBytesCapacity;
        }
        if (buf->mAudioData && aq->current_offset < total) {
            const uint32_t avail = total - aq->current_offset;
            const uint32_t rem = bytes_needed - written;
            const uint32_t take = (avail < rem) ? avail : rem;
            memcpy(dst + written,
                   static_cast<const uint8_t*>(buf->mAudioData) + aq->current_offset,
                   take);
            written += take;
            aq->current_offset += take;
        }
        if (!buf->mAudioData || aq->current_offset >= total) {
            aq->current_buf = nullptr;
            aq->current_offset = 0u;
            AudioQueueOutputCallback cb = aq->cb.load(std::memory_order_acquire);
            if (cb) {
                cb(aq->cb_ctx.load(std::memory_order_acquire), aq, buf);
            }
        }
    }
}

#ifdef __ANDROID__
aaudio_data_callback_result_t aaudio_queue_callback(
    AAudioStream* stream, void* userData, void* audioData, int32_t numFrames) {
    auto* aq = static_cast<BirAudioQueue*>(userData);
    if (!aq || !audioData || numFrames <= 0) {
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    const int32_t stream_ch = stream ? AAudioStream_getChannelCount(stream) : 0;
    const uint32_t ch = (stream_ch > 0)
        ? static_cast<uint32_t>(stream_ch)
        : sanitize_channels(aq->channels.load(std::memory_order_acquire));
    const uint32_t frames = static_cast<uint32_t>(numFrames);
    const uint32_t byte_size = frames * ch * static_cast<uint32_t>(sizeof(int16_t));

    if (!aq->running.load(std::memory_order_acquire)) {
        memset(audioData, 0, byte_size);
        return AAUDIO_CALLBACK_RESULT_STOP;
    }

    aq_consume_pcm(aq, static_cast<uint8_t*>(audioData), byte_size);
    aq->rendered_frames.fetch_add(frames, std::memory_order_release);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}
#endif

void* audio_queue_pump_thread(void* arg) {
    auto* aq = static_cast<BirAudioQueue*>(arg);
    const uint32_t effective_sr = sanitize_sample_rate(aq->sample_rate.load(std::memory_order_acquire));
    const uint32_t effective_ch = sanitize_channels(aq->channels.load(std::memory_order_acquire));
    const uint32_t frames_per_slice = effective_sr / 50u; // 20ms @ 48kHz = 960 frames
    std::vector<uint8_t> pcm(
        static_cast<size_t>(frames_per_slice) * effective_ch * sizeof(int16_t), 0u);

    while (aq->running.load(std::memory_order_acquire)) {
        aq_consume_pcm(aq, pcm.data(), static_cast<uint32_t>(pcm.size()));
        aq->rendered_frames.fetch_add(frames_per_slice, std::memory_order_release);
        usleep(20000);
    }
    return nullptr;
}

void stop_audio_queue(BirAudioQueue* aq, bool clear_pending) {
    if (!aq) return;
    std::lock_guard<std::mutex> lk(aq->mu);
    aq->running.store(false, std::memory_order_release);
#ifdef __ANDROID__
    stop_aaudio_stream(aq->aaudio_stream);
#endif
    if (aq->pthread_active && !pthread_equal(pthread_self(), aq->thread)) {
        pthread_join(aq->thread, nullptr);
        aq->pthread_active = false;
    }
    if (clear_pending) {
        std::lock_guard<std::mutex> qlk(aq->enqueue_mu);
        aq->current_buf = nullptr;
        aq->current_offset = 0u;
        const size_t tail = aq->ring_tail.load(std::memory_order_acquire);
        aq->ring_head.store(tail, std::memory_order_release);
    }
}

int32_t ca_AudioQueueNewOutput(
    const AudioStreamBasicDescription* inFormat,
    AudioQueueOutputCallback inCallbackProc,
    void* inUserData,
    void*,
    void*,
    uint32_t,
    void** outAQ) {
    if (!outAQ) return kAudioParamErr;
    auto* aq = new BirAudioQueue();
    if (inFormat) {
        aq->format = *inFormat;
        if (inFormat->mSampleRate >= 8000.0 && inFormat->mSampleRate <= 192000.0) {
            aq->sample_rate.store(static_cast<uint32_t>(inFormat->mSampleRate), std::memory_order_release);
        }
        if (inFormat->mChannelsPerFrame >= 1u && inFormat->mChannelsPerFrame <= 2u) {
            aq->channels.store(inFormat->mChannelsPerFrame, std::memory_order_release);
        }
    } else {
        aq->format.mSampleRate = 48000.0;
        aq->format.mChannelsPerFrame = 2u;
        aq->format.mBitsPerChannel = 16u;
        aq->format.mFramesPerPacket = 1u;
        aq->format.mBytesPerFrame = 4u;
        aq->format.mBytesPerPacket = 4u;
    }
    aq->cb_ctx.store(inUserData, std::memory_order_release);
    aq->cb.store(inCallbackProc, std::memory_order_release);
    *outAQ = aq;
    return 0;
}

int32_t ca_AudioQueueStart(void* inAQ, const void*) {
    if (!inAQ) return kAudioParamErr;
    auto* aq = static_cast<BirAudioQueue*>(inAQ);
    std::lock_guard<std::mutex> lk(aq->mu);
    if (aq->running.load(std::memory_order_acquire)) {
        return 0;
    }
    if (aq->pthread_active && !pthread_equal(pthread_self(), aq->thread)) {
        pthread_join(aq->thread, nullptr);
        aq->pthread_active = false;
    }
    aq->running.store(true, std::memory_order_release);
#ifdef __ANDROID__
    if (start_aaudio_stream(
            aq->sample_rate.load(std::memory_order_acquire),
            aq->channels.load(std::memory_order_acquire),
            aaudio_queue_callback,
            aq,
            &aq->aaudio_stream)) {
        return 0;
    }
#endif
    if (pthread_create(&aq->thread, nullptr, audio_queue_pump_thread, aq) == 0) {
        aq->pthread_active = true;
        return 0;
    }
    aq->running.store(false, std::memory_order_release);
    return kAudioParamErr;
}

int32_t ca_AudioQueueStop(void* inAQ, uint8_t inImmediate) {
    if (!inAQ) return kAudioParamErr;
    stop_audio_queue(static_cast<BirAudioQueue*>(inAQ), inImmediate != 0u);
    return 0;
}

int32_t ca_AudioQueuePause(void* inAQ) {
    if (!inAQ) return kAudioParamErr;
    stop_audio_queue(static_cast<BirAudioQueue*>(inAQ), false);
    return 0;
}

int32_t ca_AudioQueueFlush(void* inAQ) {
    return inAQ ? 0 : kAudioParamErr;
}

int32_t ca_AudioQueueReset(void* inAQ) {
    if (!inAQ) return kAudioParamErr;
    auto* aq = static_cast<BirAudioQueue*>(inAQ);
    std::lock_guard<std::mutex> qlk(aq->enqueue_mu);
    const size_t tail = aq->ring_tail.load(std::memory_order_acquire);
    aq->ring_head.store(tail, std::memory_order_release);
    return 0;
}

int32_t ca_AudioQueueAllocateBuffer(void* inAQ, uint32_t inBufferByteSize, AudioQueueBuffer** outBuffer) {
    if (!inAQ || !outBuffer) return kAudioParamErr;
    auto* aq = static_cast<BirAudioQueue*>(inAQ);
    const uint32_t cap = (inBufferByteSize > 0u) ? inBufferByteSize : 4096u;
    void* mem = malloc(cap);
    if (!mem) return kAudioMemFullErr;
    memset(mem, 0, cap);

    auto* buf = new AudioQueueBuffer{};
    buf->mAudioDataBytesCapacity = cap;
    buf->mAudioData = mem;
    buf->mAudioDataByteSize = 0u;

    {
        std::lock_guard<std::mutex> lk(aq->mu);
        aq->allocated_buffers.push_back(buf);
    }
    *outBuffer = buf;
    return 0;
}

int32_t ca_AudioQueueFreeBuffer(void* inAQ, AudioQueueBuffer* inBuffer) {
    if (!inAQ || !inBuffer) return kAudioParamErr;
    auto* aq = static_cast<BirAudioQueue*>(inAQ);
    {
        std::lock_guard<std::mutex> lk(aq->mu);
        for (size_t i = 0; i < aq->allocated_buffers.size(); ++i) {
            if (aq->allocated_buffers[i] == inBuffer) {
                aq->allocated_buffers.erase(aq->allocated_buffers.begin() + static_cast<ptrdiff_t>(i));
                break;
            }
        }
    }
    free(inBuffer->mAudioData);
    delete inBuffer;
    return 0;
}

int32_t ca_AudioQueueEnqueueBuffer(
    void* inAQ, AudioQueueBuffer* inBuffer, uint32_t, const void*) {
    if (!inAQ || !inBuffer) return kAudioParamErr;
    auto* aq = static_cast<BirAudioQueue*>(inAQ);
    std::lock_guard<std::mutex> qlk(aq->enqueue_mu);
    const size_t tail = aq->ring_tail.load(std::memory_order_relaxed);
    const size_t head = aq->ring_head.load(std::memory_order_acquire);
    if ((tail - head) >= BirAudioQueue::kMaxQueuedBuffers) {
        return kAudioMemFullErr;
    }
    aq->ring[tail % BirAudioQueue::kMaxQueuedBuffers] = inBuffer;
    aq->ring_tail.store(tail + 1u, std::memory_order_release);
    return 0;
}

int32_t ca_AudioQueueDispose(void* inAQ, uint8_t inImmediate) {
    if (!inAQ) return kAudioParamErr;
    (void)inImmediate;
    auto* aq = static_cast<BirAudioQueue*>(inAQ);
    stop_audio_queue(aq, true);
    for (AudioQueueBuffer* buf : aq->allocated_buffers) {
        if (buf) {
            free(buf->mAudioData);
            delete buf;
        }
    }
    aq->allocated_buffers.clear();
    delete aq;
    return 0;
}

} // namespace
} // namespace bir

extern "C" void* bir_resolve_audio_symbol(const char* s) {
    if (!s) return nullptr;
    if (strcmp(s, "AudioComponentFindNext") == 0) return reinterpret_cast<void*>(bir::ca_AudioComponentFindNext);
    if (strcmp(s, "AudioComponentInstanceNew") == 0) return reinterpret_cast<void*>(bir::ca_AudioComponentInstanceNew);
    if (strcmp(s, "AudioComponentInstanceDispose") == 0) return reinterpret_cast<void*>(bir::ca_AudioComponentInstanceDispose);
    if (strcmp(s, "AudioUnitInitialize") == 0) return reinterpret_cast<void*>(bir::ca_AudioUnitInitialize);
    if (strcmp(s, "AudioUnitUninitialize") == 0) return reinterpret_cast<void*>(bir::ca_AudioUnitUninitialize);
    if (strcmp(s, "AudioUnitSetProperty") == 0) return reinterpret_cast<void*>(bir::ca_AudioUnitSetProperty);
    if (strcmp(s, "AudioOutputUnitStart") == 0) return reinterpret_cast<void*>(bir::ca_AudioOutputUnitStart);
    if (strcmp(s, "AudioOutputUnitStop") == 0) return reinterpret_cast<void*>(bir::ca_AudioOutputUnitStop);
    if (strcmp(s, "AudioQueueNewOutput") == 0) return reinterpret_cast<void*>(bir::ca_AudioQueueNewOutput);
    if (strcmp(s, "AudioQueueStart") == 0) return reinterpret_cast<void*>(bir::ca_AudioQueueStart);
    if (strcmp(s, "AudioQueueStop") == 0) return reinterpret_cast<void*>(bir::ca_AudioQueueStop);
    if (strcmp(s, "AudioQueueDispose") == 0) return reinterpret_cast<void*>(bir::ca_AudioQueueDispose);
    if (strcmp(s, "AudioQueueAllocateBuffer") == 0) return reinterpret_cast<void*>(bir::ca_AudioQueueAllocateBuffer);
    if (strcmp(s, "AudioQueueFreeBuffer") == 0) return reinterpret_cast<void*>(bir::ca_AudioQueueFreeBuffer);
    if (strcmp(s, "AudioQueueEnqueueBuffer") == 0) return reinterpret_cast<void*>(bir::ca_AudioQueueEnqueueBuffer);
    if (strcmp(s, "AudioQueuePause") == 0) return reinterpret_cast<void*>(bir::ca_AudioQueuePause);
    if (strcmp(s, "AudioQueueFlush") == 0) return reinterpret_cast<void*>(bir::ca_AudioQueueFlush);
    if (strcmp(s, "AudioQueueReset") == 0) return reinterpret_cast<void*>(bir::ca_AudioQueueReset);
    return nullptr;
}
