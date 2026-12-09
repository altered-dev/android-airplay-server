#ifndef PAPERPLANE_MIRROR_ONSET_H
#define PAPERPLANE_MIRROR_ONSET_H

#include "audio_time.h"
#include <algorithm>
#include <atomic>
#include <climits>
#include <cstddef>
#include <cstdint>

// A SETUP starts a generation after the previous RTP producer, codec drain and
// enabled output callback have quiesced. All timestamps use CLOCK_MONOTONIC.
class MirrorOnset {
public:
    void begin(int64_t setupNs) {
        mGeneration.store(0);
        mEncoded.store(-setupNs);
        mDecoded.store(-setupNs);
        mOutput.store(-setupNs);
        mGeneration.store(setupNs);
    }

    void disable() {
        mGeneration.store(0);
        mEncoded.store(Disabled);
        mDecoded.store(Disabled);
        mOutput.store(Disabled);
    }

    void encoded() {
        const auto start = mEncoded.load(std::memory_order_relaxed);
        if (pending(start)) record(mEncoded, start, monoNs());
    }

    void decoded(const int16_t *pcm, size_t count) {
        const auto start = mDecoded.load(std::memory_order_relaxed);
        if (pending(start) && hasSignal(pcm, count)) record(mDecoded, start, monoNs());
    }

    void output(const int16_t *pcm, size_t count, int64_t callbackNs) {
        const auto start = mOutput.load(std::memory_order_relaxed);
        if (pending(start) && hasSignal(pcm, count)) record(mOutput, start, callbackNs);
    }

    struct Snapshot { int32_t encodedMs = -1, decodedMs = -1, outputMs = -1; };

    Snapshot snapshot() const {
        const int64_t generation = mGeneration.load();
        if (generation == 0) return {};
        const Snapshot phases{result(mEncoded), result(mDecoded), result(mOutput)};
        return generation == mGeneration.load() ? phases : Snapshot{};
    }

private:
    // A pending phase carries the negative SETUP timestamp, which uniquely
    // identifies the generation. A late writer cannot replace a newer phase.
    static constexpr int64_t Disabled = INT64_MIN;
    static bool pending(int64_t start) { return start < 0 && start != Disabled; }

    static bool hasSignal(const int16_t *pcm, size_t count) {
        return std::any_of(pcm, pcm + count, [](int16_t sample) { return sample != 0; });
    }

    static void record(std::atomic<int64_t> &phase, int64_t start, int64_t nowNs) {
        const int64_t elapsedNs = nowNs + start;
        if (elapsedNs < 0 || elapsedNs / 1'000'000 > INT32_MAX) return;
        phase.compare_exchange_strong(start, elapsedNs / 1'000'000, std::memory_order_relaxed);
    }

    static int32_t result(const std::atomic<int64_t> &phase) {
        const auto ms = phase.load();
        return ms >= 0 ? (int32_t)ms : -1;
    }

    static_assert(std::atomic<int64_t>::is_always_lock_free);
    std::atomic<int64_t> mGeneration{0}; // off the realtime path
    std::atomic<int64_t> mEncoded{Disabled}, mDecoded{Disabled}, mOutput{Disabled};
};

#endif
