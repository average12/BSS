#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>
#include <algorithm>

namespace bss {

// Lock-free Single-Producer Single-Consumer (SPSC) stereo float32 ring buffer.
// Capacity is always a power of two (in stereo frames).
class StereoRingBuffer {
public:
    explicit StereoRingBuffer(size_t capacityFrames = 16384) {
        size_t cap = 1024;
        while (cap < capacityFrames) cap <<= 1;
        capacity_ = cap;
        mask_ = cap - 1;
        data_.assign(cap * 2, 0.0f);
    }

    // Consumer-safe clear: advances readPos_ to current writePos_ without mutating writePos_.
    // Eliminates SPSC wrap-around data race if the producer is concurrently writing!
    void clear() {
        const size_t w = writePos_.load(std::memory_order_acquire);
        readPos_.store(w, std::memory_order_release);
    }

    // Only call when BOTH producer and consumer are stopped.
    void resetStopped() {
        readPos_.store(0, std::memory_order_relaxed);
        writePos_.store(0, std::memory_order_release);
    }

    size_t availableRead() const {
        const size_t w = writePos_.load(std::memory_order_acquire);
        const size_t r = readPos_.load(std::memory_order_relaxed);
        return w - r;
    }

    size_t availableWrite() const {
        const size_t w = writePos_.load(std::memory_order_relaxed);
        const size_t r = readPos_.load(std::memory_order_acquire);
        return capacity_ - (w - r);
    }

    // Write interleaved stereo frames. Returns actual number of stereo frames written.
    size_t write(const float* interleavedStereo, size_t frames) {
        const size_t avail = availableWrite();
        const size_t toWrite = std::min(frames, avail);
        if (toWrite == 0) return 0;

        const size_t w = writePos_.load(std::memory_order_relaxed);
        const size_t idx = w & mask_;
        const size_t first = std::min(toWrite, capacity_ - idx);
        std::memcpy(&data_[idx * 2], interleavedStereo, first * 2 * sizeof(float));
        if (toWrite > first) {
            std::memcpy(&data_[0], interleavedStereo + first * 2, (toWrite - first) * 2 * sizeof(float));
        }
        writePos_.store(w + toWrite, std::memory_order_release);
        return toWrite;
    }

    // Read interleaved stereo frames.
    size_t read(float* outInterleavedStereo, size_t frames) {
        const size_t avail = availableRead();
        const size_t toRead = std::min(frames, avail);
        if (toRead == 0) return 0;

        const size_t r = readPos_.load(std::memory_order_relaxed);
        const size_t idx = r & mask_;
        const size_t first = std::min(toRead, capacity_ - idx);
        std::memcpy(outInterleavedStereo, &data_[idx * 2], first * 2 * sizeof(float));
        if (toRead > first) {
            std::memcpy(outInterleavedStereo + first * 2, &data_[0], (toRead - first) * 2 * sizeof(float));
        }
        readPos_.store(r + toRead, std::memory_order_release);
        return toRead;
    }

    // Skip oldest frames (consumer thread only, used to prevent latency buildup on clock drift)
    void discard(size_t frames) {
        const size_t avail = availableRead();
        const size_t skip = std::min(frames, avail);
        const size_t r = readPos_.load(std::memory_order_relaxed);
        readPos_.store(r + skip, std::memory_order_release);
    }

    size_t capacity() const { return capacity_; }

private:
    size_t capacity_ = 0;
    size_t mask_ = 0;
    std::vector<float> data_;
    alignas(64) std::atomic<size_t> readPos_{0};
    alignas(64) std::atomic<size_t> writePos_{0};
};

} // namespace bss
