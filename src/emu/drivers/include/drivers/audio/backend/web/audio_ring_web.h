// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace eka2l1::drivers {
    // Lock-free SPSC stereo float32 ring buffer (power-of-two capacity).
    // Header-only so host unit tests can verify ring behavior without Emscripten.
    class web_audio_ring {
    public:
        static constexpr std::size_t kCapacityFrames = 16384; // ~341ms at 48kHz
        static constexpr std::size_t kChannels = 2;
        static constexpr std::size_t kMask = kCapacityFrames - 1;

        void reset() {
            read_pos_.store(0, std::memory_order_release);
            write_pos_.store(0, std::memory_order_release);
        }

        std::size_t available_read() const {
            const std::uint64_t w = write_pos_.load(std::memory_order_acquire);
            const std::uint64_t r = read_pos_.load(std::memory_order_relaxed);
            return static_cast<std::size_t>(w - r);
        }

        std::size_t available_write() const {
            return kCapacityFrames - available_read();
        }

        std::size_t write(const float *interleaved_stereo, const std::size_t frames) {
            const std::uint64_t r = read_pos_.load(std::memory_order_acquire);
            const std::uint64_t w = write_pos_.load(std::memory_order_relaxed);
            const std::size_t free_frames = kCapacityFrames - static_cast<std::size_t>(w - r);
            const std::size_t to_write = std::min(frames, free_frames);
            if (to_write < frames) {
                overruns_.fetch_add(frames - to_write, std::memory_order_relaxed);
            }
            if (to_write == 0) {
                return 0;
            }
            const std::size_t start = static_cast<std::size_t>(w & kMask);
            const std::size_t first = std::min(to_write, kCapacityFrames - start);
            std::memcpy(&samples_[start * kChannels], interleaved_stereo, first * kChannels * sizeof(float));
            const std::size_t second = to_write - first;
            if (second > 0) {
                std::memcpy(&samples_[0], interleaved_stereo + first * kChannels, second * kChannels * sizeof(float));
            }
            write_pos_.store(w + to_write, std::memory_order_release);
            produced_.fetch_add(to_write, std::memory_order_relaxed);
            return to_write;
        }

        std::size_t read(float *interleaved_stereo, const std::size_t max_frames) {
            const std::uint64_t w = write_pos_.load(std::memory_order_acquire);
            const std::uint64_t r = read_pos_.load(std::memory_order_relaxed);
            const std::size_t avail = static_cast<std::size_t>(w - r);
            const std::size_t to_read = std::min(max_frames, avail);
            if (to_read == 0) {
                return 0;
            }
            const std::size_t start = static_cast<std::size_t>(r & kMask);
            const std::size_t first = std::min(to_read, kCapacityFrames - start);
            std::memcpy(interleaved_stereo, &samples_[start * kChannels], first * kChannels * sizeof(float));
            const std::size_t second = to_read - first;
            if (second > 0) {
                std::memcpy(interleaved_stereo + first * kChannels, &samples_[0], second * kChannels * sizeof(float));
            }
            read_pos_.store(r + to_read, std::memory_order_release);
            consumed_.fetch_add(to_read, std::memory_order_relaxed);
            return to_read;
        }

        std::uint64_t produced_frames() const { return produced_.load(std::memory_order_relaxed); }
        std::uint64_t consumed_frames() const { return consumed_.load(std::memory_order_relaxed); }
        std::uint64_t overrun_frames() const { return overruns_.load(std::memory_order_relaxed); }

    private:
        std::array<float, kCapacityFrames * kChannels> samples_{};
        std::atomic<std::uint64_t> read_pos_{ 0 };
        std::atomic<std::uint64_t> write_pos_{ 0 };
        std::atomic<std::uint64_t> produced_{ 0 };
        std::atomic<std::uint64_t> consumed_{ 0 };
        std::atomic<std::uint64_t> overruns_{ 0 };
    };
}
