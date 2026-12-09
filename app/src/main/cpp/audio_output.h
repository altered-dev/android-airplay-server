#ifndef AUDIO_OUTPUT_H
#define AUDIO_OUTPUT_H

#include <oboe/Oboe.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

#include "log_sink.h"
#include "timeline_buffer.h"

class AudioOutput;

// https://github.com/google/oboe/wiki/TechNote_HowToAvoidCrashes#avoid-deleting-objects-that-are-used-by-callbacks
/*
 * oboe data/error callbacks. oboe can invoke these even after stop()/close():
 * this object owns refs to everything the callbacks touch: a late callback can never
 * reach freed state. holds only weak_ptr to AudioOutput to break the ownership cycles
 * AudioOutput -> OboeCallbacks -> AudioOutput and
 * AudioOutput -> oboe::AudioStream -> OboeCallbacks -> AudioOutput
 */
class OboeCallbacks : public oboe::AudioStreamDataCallback,
                      public oboe::AudioStreamErrorCallback {
public:
    OboeCallbacks(std::shared_ptr<TimelineBuffer> timeline, std::shared_ptr<LogSink> log,
                  int channels)
        : mTimeline(std::move(timeline)), mLog(std::move(log)), mChannels(channels) {}

    void setClientGain(float g) { mClientGain.store(g, std::memory_order_relaxed); }

    // The backend may deliver an already scheduled callback after close. Drain the
    // reader before handing the consumer side of the SPSC ring to another thread.
    void silenceAndDrain() {
        mEnabled.store(false);
        while (mReaders.load() != 0) std::this_thread::yield();
    }

    oboe::DataCallbackResult onAudioReady(oboe::AudioStream *, void *audioData,
                                          int32_t numFrames) override {
        auto *out = static_cast<int16_t *>(audioData);
        mReaders.fetch_add(1);
        if (!mEnabled.load()) {
            memset(out, 0, (size_t)numFrames * mChannels * sizeof(*out));
            mReaders.fetch_sub(1);
            return oboe::DataCallbackResult::Continue;
        }
        const int64_t callbackNs = mTimeline->read(out, numFrames);

        const float gain = mClientGain.load(std::memory_order_relaxed);
        if (gain < 1.0f) {
            const size_t n = (size_t)numFrames * mChannels;
            for (size_t i = 0; i < n; i++) out[i] = (int16_t)(out[i] * gain);
        }
        mTimeline->observeOutput(out, (size_t)numFrames * mChannels, callbackNs);
        mReaders.fetch_sub(1);
        return oboe::DataCallbackResult::Continue;
    }

    void onErrorAfterClose(oboe::AudioStream *, oboe::Result error) override;  // needs AudioOutput

private:
    friend class AudioOutput;

    std::shared_ptr<TimelineBuffer> mTimeline;
    std::shared_ptr<LogSink> mLog;
    const int mChannels;
    std::atomic<float> mClientGain{1.0f};
    std::atomic<bool> mEnabled{false};
    std::atomic<uint32_t> mReaders{0};
    std::weak_ptr<AudioOutput> mOwner;
};

/*
 * low-latency audio output via oboe (AAudio or OpenSL ES). data callback pulls PCM from
 * TimelineBuffer and applies sender gain; transparently handles device-loss errors
 * (e.g. BT/headset change)
 */
class AudioOutput : public std::enable_shared_from_this<AudioOutput> {
public:
    static std::shared_ptr<AudioOutput> create(int sampleRate, int channels, int oboeBufferFrames,
                                               bool lowLatency,
                                               std::shared_ptr<TimelineBuffer> timeline,
                                               std::shared_ptr<LogSink> log) {
        return std::make_shared<AudioOutput>(sampleRate, channels, oboeBufferFrames,
                                                 lowLatency, std::move(timeline), std::move(log));
    }

    AudioOutput(int sampleRate, int channels, int oboeBufferFrames, bool lowLatency,
                std::shared_ptr<TimelineBuffer> timeline, std::shared_ptr<LogSink> log)
        : mSampleRate(sampleRate), mChannels(channels), mOboeBufferFrames(oboeBufferFrames),
          mLowLatency(lowLatency), mTimeline(std::move(timeline)), mLog(std::move(log)) {}

    ~AudioOutput() { stop(); }

    bool start() {
        std::unique_lock<std::mutex> lk(mLock);
        mClosing = false;
        if (mStream) {
            if (startLocked()) return true;
            lk.unlock();
            stop();
            lk.lock();
            mClosing = false;
        }
        if (!openLocked()) return false;
        if (startLocked()) return true;
        lk.unlock();
        stop();
        return false;
    }

    bool standby() {
        std::shared_ptr<oboe::AudioStream> stream;
        {
            std::lock_guard<std::mutex> lk(mLock);
            mClosing = true;
            if (!mStream) return false;
            mCallbacks->silenceAndDrain();
            stream = mStream;
        }
        using State = oboe::StreamState;
        using Result = oboe::Result;
        constexpr int64_t timeoutNs = 250'000'000;
        if (stream->getState() == State::Flushed) return true;
        if (stream->pause(timeoutNs) == Result::OK && stream->flush(timeoutNs) == Result::OK
                && stream->getState() == State::Flushed) return true;
        stop();
        return false;
    }

    void stop() {
        std::shared_ptr<oboe::AudioStream> stream;
        {
            std::lock_guard<std::mutex> lk(mLock);
            mClosing = true;
            if (!mStream) return;
            mCallbacks->silenceAndDrain();
            stream = std::move(mStream);
        }
        stream->stop();
        stream->close();
    }

    void setClientGain(float gain) {
        std::lock_guard<std::mutex> lk(mLock);
        mClientGain = gain;
        if (mCallbacks) mCallbacks->setClientGain(gain);
    }

    // packed: nests into AudioDebugData with fixed layout
    struct __attribute__((packed)) Debug {
        int32_t xrun;  // cumulative
    };
    Debug debugInfo() {
        std::unique_lock<std::mutex> lk(mLock, std::try_to_lock);
        if (lk.owns_lock() && mStream) {
            auto r = mStream->getXRunCount();
            if (r) mLastXrun = r.value();
        }
        return Debug{mLastXrun};
    }

private:
    friend class OboeCallbacks;

    // oboe error thread, on device loss: reopen and restart unless tearing down
    void reopenAfterError(const OboeCallbacks *source, oboe::AudioStream *stream) {
        std::unique_lock<std::mutex> lk(mLock);
        if (mCallbacks.get() != source || mStream.get() != stream || mClosing) return;
        mCallbacks->silenceAndDrain();
        mStream.reset();
        mTimeline->reprime();
        if (openLocked() && !startLocked()) {
            // Detach while still holding the identity lock. Another start/stop may
            // already own a newer stream by the time this error callback returns.
            auto failed = std::move(mStream);
            mCallbacks->silenceAndDrain();
            lk.unlock();
            failed->close();
        }
    }

    bool startLocked() {
        mCallbacks->mEnabled.store(true);
        if (mStream->start() == oboe::Result::OK) return true;
        mClosing = true;
        mCallbacks->silenceAndDrain();
        return false;
    }

    bool openLocked() {  // caller holds mLock
        // see: https://developer.android.com/games/sdk/oboe/low-latency-audio
        mCallbacks = std::make_shared<OboeCallbacks>(mTimeline, mLog, mChannels);
        mCallbacks->mOwner = shared_from_this();
        mCallbacks->setClientGain(mClientGain);
        oboe::AudioStreamBuilder b;
        b.setDirection(oboe::Direction::Output)
            ->setSharingMode(oboe::SharingMode::Shared)
            ->setFormat(oboe::AudioFormat::I16)
            ->setChannelCount(mChannels)
            ->setSampleRate(mSampleRate)
            ->setSampleRateConversionQuality(oboe::SampleRateConversionQuality::Medium)
            ->setContentType(oboe::ContentType::Music)
            ->setDataCallback(mCallbacks)
            ->setErrorCallback(mCallbacks);
        if (mLowLatency) {
            // game use case may enable extra latency optimizations
            b.setPerformanceMode(oboe::PerformanceMode::LowLatency)->setUsage(oboe::Usage::Game);
        } else {
            // media use case may have better quality and lower power
            b.setPerformanceMode(oboe::PerformanceMode::PowerSaving)->setUsage(oboe::Usage::Media);
        }
        oboe::Result r = b.openStream(mStream);
        if (r != oboe::Result::OK) {
            mLog->error("Failed to open Oboe stream: %s", oboe::convertToText(r));
            return false;
        }
        if (mOboeBufferFrames > 0) {
            mStream->setBufferSizeInFrames(mOboeBufferFrames);
        } else if (mLowLatency) {
            // smallest reasonable buffer in low-latency mode
            mStream->setBufferSizeInFrames(mStream->getFramesPerBurst() * 2);
        }

        // log what we actually got: oboe may clamp the buffer, fall back to a
        // higher-latency API, or deny the low-latency path
        const bool aaudio = mStream->getAudioApi() == oboe::AudioApi::AAudio;
        const char *api = aaudio ? "AAudio"
                        : mStream->getAudioApi() == oboe::AudioApi::OpenSLES ? "OpenSLES" : "?";
        const bool lowLatency = mStream->getPerformanceMode() == oboe::PerformanceMode::LowLatency;
        const bool mmap = aaudio && oboe::OboeExtensions::isMMapUsed(mStream.get());
        mLog->info("Oboe out: %s%s, mmap=%s, buffer=%d/%d frames, burst=%d, %d Hz",
                  api, lowLatency ? " (low-latency)" : "", mmap ? "yes" : "no",
                  mStream->getBufferSizeInFrames(), mStream->getBufferCapacityInFrames(),
                  mStream->getFramesPerBurst(), mStream->getSampleRate());
        // adaptive tuner needs final buffer size
        mTimeline->noteOutputBufferFrames(mStream->getBufferSizeInFrames());
        return true;
    }

    const int mSampleRate;
    const int mChannels;

    const int mOboeBufferFrames;
    const bool mLowLatency;

    std::shared_ptr<TimelineBuffer> mTimeline;
    std::shared_ptr<LogSink> mLog;
    bool mClosing = false;
    float mClientGain = 1.0f;
    std::shared_ptr<OboeCallbacks> mCallbacks;
    std::shared_ptr<oboe::AudioStream> mStream;
    std::mutex mLock;                    // guards open/close
    int32_t mLastXrun = 0;               // debug-poll thread only
};

inline void OboeCallbacks::onErrorAfterClose(oboe::AudioStream *stream, oboe::Result error) {
    // device disconnect (e.g. BT/headset change): oboe already closed the stream, ask
    // AudioOutput to reopen
    mLog->error("Oboe stream error: %s", oboe::convertToText(error));
    if (auto owner = mOwner.lock()) owner->reopenAfterError(this, stream);
}

#endif  // AUDIO_OUTPUT_H
